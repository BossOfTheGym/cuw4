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

    inline ListRange& PoolAllocatorView::range_(SegmentChunkPool* segment) {
        auto* ranges = (SegmentRanges*)SegmentPoolView{segment->pool}.reserved();
        return ranges->ranges[segment->range.size.index];
    }

    inline bool PoolAllocatorView::hot_(PoolAllocator* pools, SegmentPool* pool) {
        return SegmentPoolView{pool}.full() || list_head(&pools->pools) == &pool->list_entry;
    }

    inline void PoolAllocatorView::insert_segment_(PoolAllocator* pools, SegmentChunkPool* segment) {
        ListRange& range = range_(segment);
        ListEntry* entry = &segment->list_entry;
        if (!range.empty()) {
            range = list_range_add_before(range, range.head, entry);
            return;
        }
        ListEntry* list = &pools->segments[segment->range.size.index];
        (hot_(pools, segment->pool) ? list_push_head : list_push_tail)(list, entry);
        range = {entry, entry};
    }

    [[gnu::noinline]] inline void PoolAllocatorView::erase_segment_(SegmentChunkPool* segment) {
        ListRange& range = range_(segment);
        range = list_range_erase(range, &segment->list_entry);
    }

    // always_inline: this is the hot path, as in ArenaAllocatorView
    [[gnu::always_inline]] inline void* PoolAllocatorView::allocate(uint64 size, PoolSize pool_size) {
        CachedChunk& cached = pools->cached_chunks[pool_size.index];
        if (void* chunk = cached.chunk) [[unlikely]] {
            cached.chunk = nullptr;
            SegmentChunkPoolView{cached.segment}.begin_use(chunk, size);
            return chunk;
        }

        auto* segment = cuw4_field_to_obj(list_head(&pools->segments[pool_size.index]), SegmentChunkPool, list_entry);
        if (!segment) [[unlikely]] {
            segment = add_segment_(pools, pool_size);
            if (!segment) {
                return nullptr;
            }
        }
        SegmentChunkPoolView view{segment};
        void* chunk = view.allocate(size);
        CUW4_ASSERT(chunk, "a full segment is in a list");
        if (view.full()) [[unlikely]] {
            erase_segment_(segment);
        }
        return chunk;
    }

    inline void* PoolAllocatorView::allocate_from(SegmentPool* pool, uint64 size, PoolSize pool_size) {
        SegmentPoolView view{pool};
        CUW4_CHECK(view.layout().reserved_size >= sizeof(SegmentRanges), "segment pool has no place for ranges");
        new (view.reserved()) SegmentRanges{};
        list_push_head(&pools->pools, &pool->list_entry);
        void* chunk = allocate(size, pool_size);
        CUW4_CHECK(chunk, "segment pool cannot serve the request it was chosen for");
        return chunk;
    }

    [[gnu::noinline]] inline SegmentChunkPool* PoolAllocatorView::add_segment_(PoolAllocator* pools, PoolSize pool_size) {
        SegmentChunkPool* segment = std::exchange(pools->cached_segments[pool_size.index], {}).segment;
        for (ListEntry* entry = list_head(&pools->pools); entry && !segment;) {
            ListEntry* next = list_next(&pools->pools, entry);
            SegmentPoolView pool{cuw4_field_to_obj(entry, SegmentPool, list_entry)};
            segment = pool.acquire(pool_size);
            if (pool.full()) {
                list_erase(entry);
            }
            entry = next;
        }
        for (uint32 i = 0; i < PoolSize::num_sizes && !segment; i++) {
            CachedSegment& cached = pools->cached_segments[i];
            if (cached.segment && SegmentPoolView{cached.pool}.change_size(cached.segment, pool_size)) {
                segment = std::exchange(cached, {}).segment;
            }
        }
        if (segment) {
            insert_segment_(pools, segment);
        }
        return segment;
    }

    [[gnu::always_inline]] inline SegmentPool* PoolAllocatorView::deallocate(
        SegmentPool* pool, void* chunk, uint64 size, PoolSize pool_size
    ) {
        SegmentChunkPool* segment = SegmentPoolView{pool}.segment(chunk);
        SegmentChunkPoolView view{segment};
        view.end_use(chunk, size, pool_size);
        // the segment stays where it is, there is nothing the cache could save
        if (!view.full() && view.num_used() > 1) [[likely]] {
            view.put(chunk);
            return nullptr;
        }
        CachedChunk& cached = pools->cached_chunks[pool_size.index];
        if (!cached.chunk) {
            cached = {chunk, segment, pool};
            return nullptr;
        }
        return put_(pool, segment, chunk);
    }

    inline SegmentPool* PoolAllocatorView::put_(SegmentPool* pool, SegmentChunkPool* segment, void* chunk) {
        SegmentChunkPoolView view{segment};
        const bool was_full = view.full();
        view.put(chunk);
        return was_full || view.empty() ? place_segment_(pools, pool, segment, was_full) : nullptr;
    }

    [[gnu::noinline]] inline SegmentPool* PoolAllocatorView::place_segment_(
        PoolAllocator* pools, SegmentPool* pool, SegmentChunkPool* segment, bool was_full
    ) {
        SegmentChunkPoolView view{segment};
        if (was_full && !view.empty()) {
            insert_segment_(pools, segment);
        }
        if (!was_full && view.empty()) {
            erase_segment_(segment);
        }
        if (!view.empty()) {
            return nullptr;
        }
        CachedSegment& cached = pools->cached_segments[view.size().index];
        if (!cached.segment) {
            cached = {segment, pool};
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
            const bool was_full = view.full();
            result.bytes += view.size().size() * reclaim_chunks(view);
            if (was_full || view.empty()) {
                result.released = place_segment_(pools, pool, segment, was_full);
            }
        }
        return result;
    }

    inline SegmentPool* PoolAllocatorView::take_idle() {
        for (CachedChunk& cached : pools->cached_chunks) {
            if (!cached.chunk) {
                continue;
            }
            auto [chunk, segment, pool] = std::exchange(cached, {});
            if (SegmentPool* released = put_(pool, segment, chunk)) {
                return released;
            }
        }
        for (CachedSegment& cached : pools->cached_segments) {
            auto [segment, pool] = std::exchange(cached, {});
            if (!segment) {
                continue;
            }
            if (SegmentPool* released = release_segment_(pool, segment)) {
                return released;
            }
        }
        return nullptr;
    }

    inline void PoolAllocatorView::unpoison_handles() {
        auto unpoison = [](SegmentChunkPool* segment) {
            if (segment) {
                unpoison_memory(segment, sizeof(SegmentChunkPool));
            }
        };
        for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
            unpoison(pools->cached_chunks[i].segment);
            unpoison(pools->cached_segments[i].segment);
            for (ListEntry* entry = list_head(&pools->segments[i]); entry; entry = list_next(&pools->segments[i], entry)) {
                unpoison(cuw4_field_to_obj(entry, SegmentChunkPool, list_entry));
            }
        }
        for (ListEntry* entry = list_head(&pools->pools); entry; entry = list_next(&pools->pools, entry)) {
            SegmentPoolView{cuw4_field_to_obj(entry, SegmentPool, list_entry)}.unpoison_handles();
        }
    }
}
