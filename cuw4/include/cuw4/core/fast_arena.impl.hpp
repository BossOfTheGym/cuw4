#pragma once

#include <new>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/backoff.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/raw_io.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/fast_arena.hpp"

namespace cuw4 {
    [[noreturn, gnu::cold, gnu::noinline]] inline void abort_invalid_free_(ArenaShadowStatus status, const void* ptr, uint64 size) {
        RawMessage message;
        message.append("free of ").append(ptr).append(", size ").append(size).append(" is rejected by the arena shadow");
        warn(message.text());
        switch (status) {
            case ArenaShadowStatus::SizeMismatch: CUW4_ABORT("size mismatch: memory was allocated with another size");
            case ArenaShadowStatus::DoubleFree: CUW4_ABORT("double free: memory is already freed");
            default: CUW4_ABORT("invalid free: there is no allocation at this address");
        }
    }

    inline FastArenaView FastArenaView::create(Memory handle, const FastArenaConfig& config) {
        if (CUW4_FAILS(handle.fits<FastArena>(), "invalid handle memory") ||
            CUW4_FAILS(config.owner && is_aligned(config.owner, conf_owner_alignment), "invalid owner") ||
            CUW4_FAILS(config.type < ChunkHeader::num_types, "invalid type") ||
            CUW4_FAILS(config.memory && is_aligned(config.memory, conf_min_alignment), "invalid arena memory") ||
            CUW4_FAILS(config.memory_size && is_aligned(config.memory_size, conf_min_alignment), "invalid arena size") ||
            CUW4_FAILS(config.memory_size <= intpow2(conf_max_chunk_size_log2), "arena is too big")
        ) {
            return {};
        }

        ArenaShadowView shadow;
        if (config.shadow) {
            shadow = ArenaShadowView::create(config.shadow);
            if (!shadow) {
                return {};
            }
        }

        poison_memory(config.memory, config.memory_size);
        auto* arena = new (handle.ptr) FastArena{};
        arena->header = ChunkHeader::create(config.owner, config.type);
        arena->range = {config.memory, config.memory_size, shadow.shadow};
        arena->shared_range = arena->range;
        return {arena};
    }

    // bytes between top and the next aligned address
    inline uint64 FastArenaView::padding_(uint64 alignment) const {
        CUW4_ASSERT(is_alignment(alignment), "invalid alignment");
        return -((uint64)arena->range.memory + arena->top) & (alignment - 1);
    }

    // The remaining size is a multiple of conf_min_alignment, so if the size fits then the rounded size fits too.
    // Nothing is added to the size before the comparison, so a huge size does not overflow.
    inline bool FastArenaView::can_allocate(uint64 size, uint64 alignment) const {
        uint64 padding = padding_(alignment);
        return padding <= remaining() && size <= remaining() - padding;
    }

    inline void* FastArenaView::allocate(uint64 size, uint64 alignment) {
        CUW4_ASSERT(size, "size is zero");
        if (!can_allocate(size, alignment)) {
            return nullptr;
        }

        uint64 padding = padding_(alignment);
        uint64 rel_addr = arena->top + padding;
        arena->top = rel_addr + align(size, conf_min_alignment);
        arena->freed += padding;

        if (arena->range.shadow) [[unlikely]] {
            ArenaShadowView shadow{arena->range.shadow};
            shadow.record_alloc(rel_addr, size);
            if (shadow.full()) {
                arena->freed += remaining();
                arena->top = arena->range.size;
            }
        }

        void* ptr = advance_ptr(arena->range.memory, rel_addr);
        unpoison_memory(ptr, size);
        return ptr;
    }

    // noinline: keeps diagnostics out of the hot path
    [[gnu::noinline]] inline void check_free_(ArenaShadowView shadow, uint64 rel_addr, const void* ptr, uint64 size) {
        ArenaShadowStatus status = shadow.record_free(rel_addr, size);
        if (status != ArenaShadowStatus::Ok) {
            abort_invalid_free_(status, ptr, size);
        }
    }

    inline uint64 FastArenaView::release_(const FastArenaRange& range, uint64 used_size, void* ptr, uint64 size) {
        CUW4_ASSERT(size, "size is zero");
        // an address below the memory gives a huge value
        uint64 rel_addr = (uint64)subptr(ptr, range.memory);
        CUW4_CHECK(rel_addr < used_size && size <= used_size - rel_addr, "invalid free: memory is not allocated from the arena");
        CUW4_CHECK(is_aligned(rel_addr, conf_min_alignment), "invalid free: pointer is not aligned");

        if (range.shadow) [[unlikely]] {
            check_free_({range.shadow}, rel_addr, ptr, size);
        }

        uint64 rounded_size = align(size, conf_min_alignment);
        poison_memory(ptr, rounded_size);
        return rounded_size;
    }

    inline void FastArenaView::add_freed_(uint64 size) {
        CUW4_CHECK(size <= arena->top - arena->freed, "more memory is freed than allocated");
        arena->freed += size;
    }

    inline void FastArenaView::deallocate(void* ptr, uint64 size) {
        add_freed_(release_(arena->range, arena->top, ptr, size));
    }

    // top belongs to the owner thread, so the whole memory is considered to be used here
    inline RetireReclaimPtr FastArenaView::retire(void* ptr, uint64 size) {
        const FastArenaRange& range = arena->shared_range;
        uint64 amount = release_(range, range.size, ptr, size);
        return RetireReclaimView{&arena->retired}.retire_data(amount, SimpleBackoff{});
    }

    inline void FastArenaView::reclaim() {
        add_freed_(RetireReclaimView{&arena->retired}.reclaim_reset().data());
    }

    inline void FastArenaView::reset() {
        CUW4_CHECK(resettable(), "reset of an arena that is in use");
        CUW4_ASSERT(!RetireReclaimView{&arena->retired}.any_retired(), "more memory is freed than allocated");

        arena->top = 0;
        arena->freed = 0;
        if (arena->range.shadow) [[unlikely]] {
            ArenaShadowView{arena->range.shadow}.reset();
        }
        // everything is already poisoned by frees
    }

    inline FastArena* RetiredArenas::pop() {
        FastArena* arena = head;
        if (arena) {
            head = arena->next_retired;
            arena->next_retired = nullptr;
        }
        return arena;
    }
}
