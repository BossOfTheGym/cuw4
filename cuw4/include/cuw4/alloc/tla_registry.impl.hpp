#pragma once

#include <atomic>

#include <sched.h>

#include "cuw4/alloc/tla_registry.hpp"
#include "cuw4/atomic/counter.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/ptr.hpp"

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
        // the last resort, there may be orphans that nobody has found yet
        for (uint32 i = AllocatorView{allocator}.tlas().used_bound(); i > 0 && !tla; i--) {
            tla = claim_next_slot_();
        }
        if (tla) {
            start_life_(tla);
        }
        return tla;
    }

    inline ThreadLocalAllocator* TlaRegistryView::create_tla_() {
        SlotPoolView pool = AllocatorView{allocator}.tlas();
        void* slot = pool.allocate();
        if (!slot) {
            return nullptr;
        }
        auto* tla = (ThreadLocalAllocator*)slot;
        if (!tla->created) {
            ThreadLocalAllocatorConfig config{.id = pool.index(slot), .sharing = allocator->options.allocator.heap_sharing};
            for (uint32 i = 0; i < num_arena_categories; i++) {
                // arenas of a disabled category are never used, any valid size is suitable
                bool enabled = allocator->limits.max_alloc_size[i];
                config.max_chunk_size_log2[i] = enabled ? intlog2(allocator->limits.max_alloc_size[i]) : conf_max_chunk_size_log2;
            }
            CUW4_CHECK(ThreadLocalAllocatorView::create({slot, sizeof(ThreadLocalAllocator)}, config), "cannot create a tla");
            tla->created = 1;
        }
        // Somebody may still hold the lock for a moment after the tla has become free, see claim_. The previous owner of the slot has left
        // the tla empty, so it does not matter if somebody is dead.
        while (ThreadLocalAllocatorView{tla}.lock().try_lock() == RobustLockStatus::Busy) {
            sched_yield();
        }
        return tla;
    }

    inline void TlaRegistryView::start_life_(ThreadLocalAllocator* tla) {
        reset_counters(tla->stats.operations);
        tla->ops_until_reclaim = allocator->options.reclaim.retired_period;
        tla->ops_until_cleanup = allocator->options.reclaim.dead_period;
        ThreadLocalAllocatorView{tla}.set_state(TlaState::Alive);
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
        if (ThreadLocalAllocator* tla = claim_dead_(hint)) {
            clean_(tla);
        }
        if (ThreadLocalAllocator* tla = claim_next_slot_()) {
            clean_(tla);
        }
    }

    inline void TlaRegistryView::maintain(ThreadLocalAllocator* tla) {
        if (--tla->ops_until_reclaim == 0) [[unlikely]] {
            reclaim_periodically_({allocator, tla});
        }
        if (--tla->ops_until_cleanup == 0) [[unlikely]] {
            cleanup_periodically_({allocator, tla});
        }
    }

    [[gnu::noinline]] inline void TlaRegistryView::reclaim_periodically_(TlaMemoryView view) {
        const ReclaimOptions& options = view.allocator->options.reclaim;
        view.tla->ops_until_reclaim = options.retired_period;
        view.reclaim(options.max_arenas_per_reclaim);
    }

    [[gnu::noinline]] inline void TlaRegistryView::cleanup_periodically_(TlaMemoryView view) {
        view.tla->ops_until_cleanup = view.allocator->options.reclaim.dead_period;
        TlaRegistryView{view.allocator}.cleanup();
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
        return true;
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

    inline void TlaRegistryView::clean_(ThreadLocalAllocator* tla) {
        ThreadLocalAllocatorView view{tla};
        view.set_state(TlaState::Cleaning);
        {
            TlaOperationScope scope{tla};
            TlaMemoryView memory{allocator, tla};
            memory.reclaim(allocator->options.reclaim.max_arenas_per_reclaim);
            memory.release_idle();
        }
        if (!view.empty()) {
            bury_(tla);
            return;
        }
        // Nobody retires memory to an empty tla: whoever does it still has a part of some arena.
        view.set_state(TlaState::Free);
        view.lock().unlock();
        AllocatorView{allocator}.tlas().deallocate(tla);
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
