#pragma once

#include <new>
#include <utility>

#include "cuw4/arena/pool_allocator.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/segment_retire.hpp"

namespace cuw4 {
    inline PoolAllocatorView PoolAllocatorView::create(Memory memory) {
        if (CUW4_FAILS(memory.fits<PoolAllocator>(), "invalid memory")) {
            return {};
        }
        auto* pools = new (memory.ptr) PoolAllocator{};
        for (ListEntry& segments : pools->segments) {
            list_init(&segments);
        }
        list_init(&pools->pools);
        return {pools};
    }

    // always_inline: this is the hot path, as in ArenaAllocatorView
    [[gnu::always_inline]] inline void* PoolAllocatorView::allocate(uint64 size, PoolSize pool_size) {
        ListEntry* segments = &pools->segments[pool_size.index];
        auto* segment = cuw4_field_to_obj(segments->next, SegmentChunkPool, list_entry);
        if (list_empty(segments)) [[unlikely]] {
            // Not in a function: a thread that has one object of a size at a time comes here every time.
            segment = std::exchange(pools->idle_segments[pool_size.index].segment, nullptr);
            if (segment) {
                list_push_head(segments, &segment->list_entry);
            } else {
                segment = acquire_segment_(pools, pool_size);
                if (!segment) {
                    return nullptr;
                }
            }
        }
        SegmentChunkPoolView view{segment};
        void* chunk = view.take();
        if (!chunk) {
            __builtin_unreachable(); // so the caller compares the result with nullptr only if there was no segment
        }
        if (view.full()) [[unlikely]] {
            list_erase(&segment->list_entry);
        }
        view.begin_use(chunk, size);
        return chunk;
    }

    inline void* PoolAllocatorView::allocate_from(SegmentPool* pool, uint64 size, PoolSize pool_size) {
        list_push_head(&pools->pools, &pool->list_entry);
        void* chunk = allocate(size, pool_size);
        CUW4_CHECK(chunk, "segment pool cannot serve the request it was chosen for");
        return chunk;
    }

    CUW4_RARE_CALL [[gnu::noinline]] inline SegmentChunkPool* PoolAllocatorView::acquire_segment_(PoolAllocator* pools, PoolSize pool_size) {
        SegmentChunkPool* segment = nullptr;
        for (ListEntry* entry = list_head(&pools->pools); entry && !segment;) {
            ListEntry* next = list_next(&pools->pools, entry);
            SegmentPoolView pool{cuw4_field_to_obj(entry, SegmentPool, list_entry)};
            segment = pool.acquire(pool_size);
            if (pool.full()) {
                list_erase(entry);
            }
            entry = next;
        }
        if (segment) {
            list_push_head(&pools->segments[pool_size.index], &segment->list_entry);
        }
        return segment;
    }

    [[gnu::always_inline]] inline SegmentPool* PoolAllocatorView::deallocate(
        SegmentPool* pool, void* chunk, uint64 size, PoolSize pool_size
    ) {
        SegmentChunkPool* segment = SegmentPoolView{pool}.segment(chunk);
        SegmentChunkPoolView view{segment};
        view.end_use(chunk, size, pool_size);
        view.put(chunk);
        if (segment->list_entry.next) [[likely]] {
            // it is in its list and stays there: it was not full and is not empty
            if (!view.empty()) [[likely]] {
                return nullptr;
            }
            // the other half of a pair, see allocate
            IdleSegment& idle = pools->idle_segments[pool_size.index];
            if (!idle) {
                list_erase(&segment->list_entry);
                idle = {segment, pool};
                return nullptr;
            }
        }
        return place_segment_(pools, pool, segment);
    }

    CUW4_RARE_CALL [[gnu::noinline]] inline SegmentPool* PoolAllocatorView::place_segment_(
        PoolAllocator* pools, SegmentPool* pool, SegmentChunkPool* segment
    ) {
        SegmentChunkPoolView view{segment};
        ListEntry* entry = &segment->list_entry;
        const uint32 index = view.size().index;
        const bool listed = entry->next; // otherwise it was full
        if (!view.empty()) {
            if (!listed) {
                list_push_head(&pools->segments[index], entry);
            }
            return nullptr;
        }
        if (listed) {
            list_erase(entry);
        }
        IdleSegment& idle = pools->idle_segments[index];
        if (!idle) {
            idle = {segment, pool};
            return nullptr;
        }
        return PoolAllocatorView{pools}.release_segment_(pool, segment);
    }

    inline SegmentPool* PoolAllocatorView::release_segment_(SegmentPool* pool, SegmentChunkPool* segment) {
        SegmentPoolView view{pool};
        const bool was_full = view.full();
        view.release(segment);
        if (was_full && !view.empty()) {
            list_push_head(&pools->pools, &pool->list_entry);
        }
        if (!was_full && view.empty()) {
            list_erase(&pool->list_entry);
        }
        return view.empty() ? pool : nullptr;
    }

    inline PoolAllocatorView::Reclaimed PoolAllocatorView::reclaim(SegmentPool* pool) {
        Reclaimed result;
        RetiredSegments retired = reclaim_segments({pool});
        while (SegmentChunkPool* segment = retired.pop()) {
            CUW4_ASSERT(!result.released, "a segment pool with retired segments is not in use");
            SegmentChunkPoolView view{segment};
            result.bytes += view.size().size() * reclaim_chunks(view);
            result.released = place_segment_(pools, pool, segment);
        }
        return result;
    }

    inline SegmentPool* PoolAllocatorView::take_idle() {
        for (IdleSegment& idle : pools->idle_segments) {
            if (!idle) {
                continue;
            }
            if (SegmentPool* released = release_segment_(idle.pool, std::exchange(idle.segment, nullptr))) {
                return released;
            }
        }
        return nullptr;
    }

    // Full segments are in no list, they are found by a pointer or in a list of retired ones.
    inline void PoolAllocatorView::unpoison_handles() {
        auto unpoison = [](SegmentChunkPool* segment) { unpoison_memory(segment, sizeof(SegmentChunkPool)); };
        for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
            for (ListEntry* entry = list_head(&pools->segments[i]); entry; entry = list_next(&pools->segments[i], entry)) {
                unpoison(cuw4_field_to_obj(entry, SegmentChunkPool, list_entry));
            }
            if (const IdleSegment& idle = pools->idle_segments[i]) {
                unpoison(idle.segment);
            }
        }
        for (ListEntry* entry = list_head(&pools->pools); entry; entry = list_next(&pools->pools, entry)) {
            SegmentPoolView{cuw4_field_to_obj(entry, SegmentPool, list_entry)}.unpoison_handles();
        }
    }
}
