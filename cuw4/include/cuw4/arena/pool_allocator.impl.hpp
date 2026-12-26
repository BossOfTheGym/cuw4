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
        auto* segment = cuw4_field_to_obj(list_head(&pools->segments[pool_size.index]), SegmentChunkPool, list_entry);
        void* chunk = segment ? SegmentChunkPoolView{segment}.take() : nullptr;
        if (!chunk) [[unlikely]] {
            segment = find_segment_(pools, pool_size);
            if (!segment) {
                return nullptr;
            }
            chunk = SegmentChunkPoolView{segment}.take();
        }
        SegmentChunkPoolView{segment}.begin_use(chunk, size);
        return chunk;
    }

    inline void* PoolAllocatorView::allocate_from(SegmentPool* pool, uint64 size, PoolSize pool_size) {
        list_push_head(&pools->pools, &pool->list_entry);
        void* chunk = allocate(size, pool_size);
        CUW4_CHECK(chunk, "segment pool cannot serve the request it was chosen for");
        return chunk;
    }

    [[gnu::noinline]] inline SegmentChunkPool* PoolAllocatorView::find_segment_(PoolAllocator* pools, PoolSize pool_size) {
        ListEntry* segments = &pools->segments[pool_size.index];
        while (ListEntry* entry = list_head(segments)) {
            auto* segment = cuw4_field_to_obj(entry, SegmentChunkPool, list_entry);
            if (!SegmentChunkPoolView{segment}.full()) {
                return segment;
            }
            list_erase(entry);
        }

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
            list_push_head(segments, &segment->list_entry);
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
        // it is in its list and stays there, either not empty or the one that is kept
        if (segment->list_entry.next && (!view.empty() || pools->idle_segments[pool_size.index].segment == segment)) [[likely]] {
            return nullptr;
        }
        return place_segment_(pools, pool, segment);
    }

    [[gnu::noinline]] inline SegmentPool* PoolAllocatorView::place_segment_(
        PoolAllocator* pools, SegmentPool* pool, SegmentChunkPool* segment
    ) {
        SegmentChunkPoolView view{segment};
        ListEntry* entry = &segment->list_entry;
        const uint32 index = view.size().index;
        const bool listed = entry->next;
        if (!view.empty()) {
            if (!listed) {
                list_push_head(&pools->segments[index], entry);
            }
            return nullptr;
        }
        IdleSegment& idle = pools->idle_segments[index];
        if (listed) {
            list_erase(entry);
        }
        if (idle && idle.segment != segment) {
            return PoolAllocatorView{pools}.release_segment_(pool, segment);
        }
        // segments that are in use go first
        list_push_tail(&pools->segments[index], entry);
        idle = {segment, pool};
        return nullptr;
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
        RetiredSlots retired = reclaim_slots({pool});
        while (RetireSlot* slot = retired.pop()) {
            CUW4_ASSERT(!result.released, "a segment pool with retired chunks is not in use");
            SegmentChunkPool* segment = SegmentPoolView{pool}.segment_of(slot);
            SegmentChunkPoolView view{segment};
            result.bytes += view.size().size() * reclaim_chunks(view, slot);
            result.released = place_segment_(pools, pool, segment);
        }
        return result;
    }

    inline SegmentPool* PoolAllocatorView::take_idle() {
        for (IdleSegment& idle : pools->idle_segments) {
            if (!idle) {
                continue;
            }
            auto [segment, pool] = std::exchange(idle, {});
            list_erase(&segment->list_entry);
            if (SegmentPool* released = release_segment_(pool, segment)) {
                return released;
            }
        }
        return nullptr;
    }

    inline void PoolAllocatorView::unpoison_handles() {
        auto unpoison = [](SegmentChunkPool* segment) { unpoison_memory(segment, sizeof(SegmentChunkPool)); };
        for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
            for (ListEntry* entry = list_head(&pools->segments[i]); entry; entry = list_next(&pools->segments[i], entry)) {
                unpoison(cuw4_field_to_obj(entry, SegmentChunkPool, list_entry));
            }
            // it may be full, then it is in no list
            if (SegmentChunkPool* idle = pools->idle_segments[i].segment) {
                unpoison(idle);
            }
        }
        for (ListEntry* entry = list_head(&pools->pools); entry; entry = list_next(&pools->pools, entry)) {
            SegmentPoolView{cuw4_field_to_obj(entry, SegmentPool, list_entry)}.unpoison_handles();
        }
    }
}
