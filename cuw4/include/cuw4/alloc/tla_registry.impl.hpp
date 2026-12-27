#pragma once

#include <algorithm>
#include <atomic>

#include "cuw4/alloc/tla_registry.hpp"
#include "cuw4/atomic/counter.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/sys/thread.hpp"

namespace cuw4 {
    inline ThreadLocalAllocator* grave_to_tla_(GraveyardEntry* entry) {
        return cuw4_field_to_obj(entry, ThreadLocalAllocator, grave);
    }

    inline ThreadLocalAllocator* TlaRegistryView::acquire() {
        // the tla is not put back, so there is no need to change the hint
        uint32 hint = std::atomic_ref{allocator->graveyard_hint}.load(std::memory_order_relaxed);
        ThreadLocalAllocator* tla = claim_dead_(hint);
        if (!tla) {
            promote_dying_();
            tla = claim_dead_(hint);
        }
        if (!tla) {
            tla = claim_next_slot_();
        }
        if (!tla) {
            tla = create_tla_();
        }
        if (!tla) {
            tla = search_all_slots_();
        }
        if (tla) {
            start_life_(tla);
        }
        return tla;
    }

    // Every slot that is not occupied by a living thread is either found or waited for. If no thread has got a tla during the search,
    // all slots that were seen occupied had been occupied at the same time, when the search began. So nullptr means that there
    // are too many threads indeed.
    inline ThreadLocalAllocator* TlaRegistryView::search_all_slots_() {
        // A free slot that is not in the pool belongs to a thread that has not locked it yet, or it is lost because of a killed
        // process. They look the same, so the number of attempts is limited.
        constexpr uint32 max_attempts_to_get_free = 16;

        SlotPoolView pool = AllocatorView{allocator}.tlas();
        std::atomic_ref num_lives_ref{allocator->num_lives};
        for (uint32 i = 0; i < max_attempts_to_get_free;) {
            uint64 num_lives = num_lives_ref.load(std::memory_order_acquire);
            bool any_free = false;
            bool changing = false;
            for (uint32 index = 0; index < pool.used_bound(); index++) {
                auto* tla = (ThreadLocalAllocator*)pool.slot(index);
                if (tla && claim_(tla)) {
                    return tla;
                }
                any_free |= !tla || ThreadLocalAllocatorView{tla}.state() == TlaState::Free;
                changing |= tla && in_transition_(tla);
            }
            if (ThreadLocalAllocator* tla = create_tla_()) {
                return tla;
            }
            if (!changing && num_lives == num_lives_ref.load(std::memory_order_relaxed)) {
                if (!any_free) {
                    break;
                }
                i++;
            }
            yield_thread();
        }
        return nullptr;
    }

    inline ThreadLocalAllocator* TlaRegistryView::create_tla_() {
        SlotPoolView pool = AllocatorView{allocator}.tlas();
        void* slot = pool.allocate();
        if (!slot) {
            return nullptr;
        }
        auto* tla = (ThreadLocalAllocator*)slot;
        std::atomic_ref created{tla->created};
        // relaxed: the previous owner of the slot has published it through the pool
        if (!created.load(std::memory_order_relaxed)) {
            ThreadLocalAllocatorConfig config{.id = pool.index(slot), .sharing = allocator->options.allocator.heap_sharing};
            for (uint32 i = 0; i < num_arena_categories; i++) {
                // arenas of a disabled category are never used, any valid size is suitable
                bool enabled = allocator->limits.max_alloc_size[i];
                config.max_chunk_size_log2[i] = enabled ? intlog2(allocator->limits.max_alloc_size[i]) : conf_max_chunk_size_log2;
            }
            CUW4_CHECK(ThreadLocalAllocatorView::create({slot, sizeof(ThreadLocalAllocator)}, config), "cannot create a tla");
            // release: whoever sees the flag may access the lock
            created.store(1, std::memory_order_release);
        }
        // Somebody may still hold the lock for a moment after the tla has become free, see claim_ and clean_. The previous owner of the
        // slot has left the tla empty, so it does not matter if somebody is dead.
        while (ThreadLocalAllocatorView{tla}.lock().try_lock() == RobustLockStatus::Busy) {
            yield_thread();
        }
        return tla;
    }

    inline void TlaRegistryView::start_life_(ThreadLocalAllocator* tla) {
        reset_counters(tla->stats.operations);
        tla->ops_until_reclaim = allocator->options.reclaim.retired_period;
        tla->ops_until_cleanup = allocator->options.reclaim.dead_period;
        tla->ops_until_maintenance = std::min(tla->ops_until_reclaim, tla->ops_until_cleanup);
        ThreadLocalAllocatorView view{tla};
        // Before the owner is written: whoever sees the new owner sees that the number has changed, see search_all_slots_.
        std::atomic_ref{allocator->num_lives}.fetch_add(1, std::memory_order_relaxed);
        std::atomic_ref{tla->owner}.store(view.lock().holder(), std::memory_order_release);
        view.set_state(TlaState::Alive);
    }

    inline void TlaRegistryView::retire(ThreadLocalAllocator* tla) {
        {
            TlaOperationScope scope{tla};
            TlaMemoryView view{allocator, tla};
            view.reclaim(TlaMemoryView::no_limit);
            view.release_idle();
        }
        ThreadLocalAllocatorView{tla}.set_state(TlaState::Dying);
        link_dying_(tla);
    }

    inline void TlaRegistryView::cleanup() {
        promote_dying_();
        uint32 hint = std::atomic_ref{allocator->graveyard_hint}.fetch_add(1, std::memory_order_relaxed);
        const uint64 max_arenas = allocator->options.reclaim.max_arenas_per_reclaim;
        if (ThreadLocalAllocator* tla = claim_dead_(hint)) {
            clean_(tla, max_arenas);
        }
        if (ThreadLocalAllocator* tla = claim_next_slot_()) {
            clean_(tla, max_arenas);
        }
    }

    inline void TlaRegistryView::cleanup_all() {
        SlotPoolView pool = AllocatorView{allocator}.tlas();
        for (uint32 i = 0; i < pool.used_bound(); i++) {
            auto* tla = (ThreadLocalAllocator*)pool.slot(i);
            bool claimed = tla && claim_(tla);
            while (tla && !claimed && in_transition_(tla)) {
                yield_thread();
                claimed = claim_(tla);
            }
            if (claimed) {
                clean_(tla, TlaMemoryView::no_limit);
            }
        }
    }

    inline void TlaRegistryView::maintain(ThreadLocalAllocator* tla) {
        if (--tla->ops_until_maintenance == 0) [[unlikely]] {
            maintain_periodically_({allocator, tla});
        }
    }

    CUW4_RARE_CALL [[gnu::noinline]] inline void TlaRegistryView::maintain_periodically_(TlaMemoryView view) {
        const ReclaimOptions& options = view.allocator->options.reclaim;
        ThreadLocalAllocator* tla = view.tla;
        uint64 num_ops = std::min(tla->ops_until_reclaim, tla->ops_until_cleanup);
        tla->ops_until_reclaim -= num_ops;
        tla->ops_until_cleanup -= num_ops;
        if (tla->ops_until_reclaim == 0) {
            tla->ops_until_reclaim = options.retired_period;
            view.reclaim(options.max_arenas_per_reclaim);
        }
        if (tla->ops_until_cleanup == 0) {
            tla->ops_until_cleanup = options.dead_period;
            TlaRegistryView{view.allocator}.cleanup();
        }
        tla->ops_until_maintenance = std::min(tla->ops_until_reclaim, tla->ops_until_cleanup);
    }

    inline bool TlaRegistryView::claim_(ThreadLocalAllocator* tla) {
        ThreadLocalAllocatorView view{tla};
        auto claimable = [&] {
            TlaState state = view.state();
            return state != TlaState::Free && state != TlaState::Corrupted;
        };
        // the lock of a free tla may be not created yet
        if (!claimable() || view.lock().try_lock() == RobustLockStatus::Busy) {
            return false;
        }
        // the owner could have released it just now
        if (!claimable()) {
            view.lock().unlock();
            return false;
        }
        if (view.busy()) {
            view.set_state(TlaState::Corrupted);
            view.lock().unlock();
            return false;
        }
        // tells the others that the lock is not held by the thread that has used the tla
        view.set_state(TlaState::Cleaning);
        if constexpr (conf_asan_enabled) {
            // the previous user may be in another process
            for (ArenaSet& set : tla->arenas) {
                PoolAllocatorView{&set.pools}.unpoison_handles();
                SegmentArenaAllocatorView{&set.segments}.unpoison_handles();
            }
        }
        return true;
    }

    inline bool TlaRegistryView::in_transition_(ThreadLocalAllocator* tla) {
        if (!std::atomic_ref{tla->created}.load(std::memory_order_acquire)) {
            return false;
        }
        ThreadLocalAllocatorView view{tla};
        uint32 holder = view.lock().holder();
        switch (view.state()) {
            case TlaState::Corrupted: return false;
            case TlaState::Free: return holder;
            case TlaState::Dead:
            case TlaState::Cleaning: return true;
            // The thread that uses the tla holds the lock itself. Ids are reused: a visitor may have the id of the dead owner, then it
            // is not noticed until claim_ changes the state.
            default: return holder != std::atomic_ref{tla->owner}.load(std::memory_order_acquire);
        }
    }

    inline bool TlaRegistryView::claim_unlinked_(ThreadLocalAllocator* tla) {
        // From here on the owner puts the tla into the graveyard itself. If it has already tried to do it, its new state is visible.
        std::atomic_ref{tla->linked}.exchange(0, std::memory_order_acq_rel);
        if (claim_(tla)) {
            return true;
        }
        // the owner is still alive, look again later
        if (ThreadLocalAllocatorView{tla}.state() == TlaState::Dying) {
            link_dying_(tla);
        }
        return false;
    }

    inline ThreadLocalAllocator* TlaRegistryView::claim_dead_(uint32 hint) {
        while (GraveyardEntry* entry = AllocatorView{allocator}.graveyard().take_dead(hint)) {
            ThreadLocalAllocator* tla = grave_to_tla_(entry);
            if (claim_unlinked_(tla)) {
                return tla;
            }
        }
        return nullptr;
    }

    inline ThreadLocalAllocator* TlaRegistryView::claim_next_slot_() {
        SlotPoolView pool = AllocatorView{allocator}.tlas();
        uint32 num_slots = pool.used_bound();
        if (!num_slots) {
            return nullptr;
        }
        uint32 hint = std::atomic_ref{allocator->orphan_hint}.fetch_add(1, std::memory_order_relaxed);
        auto* tla = (ThreadLocalAllocator*)pool.slot(hint % num_slots);
        return tla && claim_(tla) ? tla : nullptr;
    }

    inline void TlaRegistryView::clean_(ThreadLocalAllocator* tla, uint64 max_arenas) {
        ThreadLocalAllocatorView view{tla};
        {
            TlaOperationScope scope{tla};
            TlaMemoryView memory{allocator, tla};
            memory.reclaim(max_arenas);
            memory.release_idle();
        }
        if (!view.empty()) {
            bury_(tla);
            return;
        }
        // Nobody retires memory to an empty tla: whoever does it still has a part of some arena.
        view.set_state(TlaState::Free);
        // The lock is released last: until then it is seen that the slot is on its way to the pool. The next owner waits for it.
        AllocatorView{allocator}.tlas().deallocate(tla);
        view.lock().unlock();
    }

    inline void TlaRegistryView::bury_(ThreadLocalAllocator* tla) {
        ThreadLocalAllocatorView view{tla};
        view.set_state(TlaState::Dead);
        view.lock().unlock();
        link_dead_(tla);
    }

    inline void TlaRegistryView::promote_dying_() {
        GraveyardEntry* entry = AllocatorView{allocator}.graveyard().snatch_dying();
        while (entry) {
            GraveyardEntry* next = GraveyardView::next_dying(entry);
            ThreadLocalAllocator* tla = grave_to_tla_(entry);
            if (claim_unlinked_(tla)) {
                bury_(tla);
            }
            entry = next;
        }
    }

    // acq_rel: gives the state to whoever takes the tla out if it is still linked, otherwise the entry is taken over from them
    inline void TlaRegistryView::link_dying_(ThreadLocalAllocator* tla) {
        if (!std::atomic_ref{tla->linked}.exchange(1, std::memory_order_acq_rel)) {
            AllocatorView{allocator}.graveyard().put_dying(&tla->grave);
        }
    }

    inline void TlaRegistryView::link_dead_(ThreadLocalAllocator* tla) {
        if (!std::atomic_ref{tla->linked}.exchange(1, std::memory_order_acq_rel)) {
            AllocatorView{allocator}.graveyard().put_dead(&tla->grave, tla->id);
        }
    }
}
