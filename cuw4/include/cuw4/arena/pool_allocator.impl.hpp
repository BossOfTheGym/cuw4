#pragma once

#include <algorithm>
#include <new>
#include <utility>

#include "cuw4/arena/pool_allocator.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/segment_retire.hpp"

namespace cuw4 {
    inline PoolAllocatorView PoolAllocatorView::create(Memory memory) {
        if (CUW4_FAILS(memory.fits<PoolAllocator>(), "invalid memory")) {
            return {};
        }
        auto* pools = new (memory.ptr) PoolAllocator{};
        for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
            pools->current[i] = &pools->none;
            list_init(&pools->listed[i]);
        }
        list_init(&pools->pools);
        return {pools};
    }

    // always_inline: this is the hot path, as in ArenaAllocatorView
    [[gnu::always_inline]] inline void* PoolAllocatorView::allocate(uint64 size, PoolSize pool_size) {
        CUW4_ASSERT(size && size <= pool_size.size(), "size does not fit into a chunk");
        DeferredList* list = pools->current[pool_size.index];
        if (!list->head) [[unlikely]] {
            list = refill_(pools, pool_size);
            if (!list) {
                return nullptr;
            }
        }
        void* chunk = list->head;
        void* next = load_chunk_link(chunk);
        // the next allocation reads its link and the program writes to it
        __builtin_prefetch(next, 1);
        // the program may leave the memory as it is, then the mark of a retired chunk would still be there when it is freed again
        store_chunk_link(chunk, nullptr);
        list->head = next;
        list->count--;
        begin_chunk_use(list->pool->memory, list->recorded ? list->pool->records : nullptr, chunk, size);
        return chunk;
    }

    inline void* PoolAllocatorView::allocate_from(SegmentPool* pool, uint64 size, PoolSize pool_size) {
        CUW4_CHECK(pool->layout.reserved_size >= PoolAllocator::reserved_size, "segment pool has no place for deferred chunks");
        auto* deferred = new (pool->reserved) DeferredLists{};
        for (DeferredList& list : deferred->lists) {
            list.pool = pool;
            list.recorded = pool->records != nullptr;
            list.limit = deferred_limit(size_(&list), pool->layout.segment_size());
        }
        list_push_head(&pools->pools, &pool->list_entry);
        void* chunk = allocate(size, pool_size);
        CUW4_CHECK(chunk, "segment pool cannot serve the request it was chosen for");
        return chunk;
    }

    [[gnu::always_inline]] inline SegmentPool* PoolAllocatorView::deallocate(
        SegmentPool* pool, void* chunk, uint64 size, PoolSize pool_size
    ) {
        SegmentChunkPoolView{SegmentPoolView{pool}.segment(chunk)}.end_use(chunk, size, pool_size);
        DeferredList* list = list_(pool, pool_size);
        CUW4_CHECK(chunk != list->head, "double free: the memory was freed just now");
        store_chunk_link(chunk, list->head);
        list->head = chunk;
        if (++list->count >= list->threshold) [[unlikely]] {
            return settle_(pools, list);
        }
        return nullptr;
    }

    // While a thread only allocates every operation comes here, so the usual case has no calls.
    CUW4_RARE_CALL [[gnu::noinline]] inline DeferredList* PoolAllocatorView::refill_(PoolAllocator* pools, PoolSize size) {
        DeferredList* list = pools->current[size.index];
        if (list->available) [[likely]] {
            SegmentChunkPoolView segment{SegmentPoolView{list->pool}.segment_at(list->first)};
            if (segment.size() == size && !segment.full()) [[likely]] {
                pools->any_deferred = 1;
                take_portion_(list, segment);
                set_current_threshold_(list);
                return list;
            }
        }
        return refill_slow_(pools, size);
    }

    [[gnu::noinline]] inline DeferredList* PoolAllocatorView::refill_slow_(PoolAllocator* pools, PoolSize size) {
        PoolAllocatorView view{pools};
        DeferredList*& current = pools->current[size.index];
        if (!current->available) {
            DeferredList* next = nullptr;
            if (ListEntry* entry = list_pop_head(&pools->listed[size.index])) {
                next = cuw4_field_to_obj(entry, DeferredList, list_entry);
            } else {
                next = view.acquire_segment_(size);
            }
            if (!next) {
                return nullptr;
            }
            DeferredList* previous = std::exchange(current, next);
            if (previous != next && previous != &pools->none) {
                view.set_threshold_(previous);
            }
        }
        pools->any_deferred = 1;
        if (!current->head) {
            take_portion_(current, find_segment_(current));
        }
        set_current_threshold_(current);
        return current;
    }

    CUW4_RARE_CALL [[gnu::noinline]] inline SegmentPool* PoolAllocatorView::settle_(PoolAllocator* pools, DeferredList* list) {
        PoolAllocatorView view{pools};
        pools->any_deferred = 1;
        const bool draining = list->count >= list->limit || !list->threshold;
        // if nothing is in use place_ takes care of the whole list
        if (draining && (list->count < list->taken || view.keeps_last_segment_(list))) {
            view.drop_(list, conf_drain_step);
        }
        view.place_(list);
        if (draining && list->count > list->limit / 2) {
            list->threshold = 0;
        }
        return SegmentPoolView{list->pool}.empty() ? list->pool : nullptr;
    }

    inline void PoolAllocatorView::place_(DeferredList* list) {
        CUW4_CHECK(list->count <= list->taken, "more chunks are freed than allocated");
        if (list->count == list->taken && !keeps_last_segment_(list)) {
            forget_(list);
        }
        if (!is_current_(list)) {
            const bool listed = list->list_entry.next;
            const bool useful = list->count || list->available;
            if (useful && !listed) {
                // It was full until now, so it goes first. The others become empty meanwhile.
                list_push_head(&pools->listed[size_(list).index], &list->list_entry);
            }
            if (!useful && listed) {
                list_erase(&list->list_entry);
            }
        }
        set_threshold_(list);
    }

    inline void PoolAllocatorView::set_threshold_(DeferredList* list) {
        const bool current = is_current_(list);
        if (!pools->any_deferred || (!current && !list->list_entry.next)) {
            list->threshold = 1; // the first free has to raise the flag or to link the list
        } else if (current) {
            set_current_threshold_(list);
        } else {
            list->threshold = std::min(list->limit, list->taken);
        }
    }

    inline void PoolAllocatorView::set_current_threshold_(DeferredList* list) {
        // it may have everything if there is only one segment, more than that is an error
        list->threshold = std::min(list->limit, list->taken + (list->num_segments == 1));
    }

    inline SegmentChunkPoolView PoolAllocatorView::find_segment_(DeferredList* list) {
        SegmentPoolView pool{list->pool};
        const PoolSize size = size_(list);
        CUW4_ASSERT(list->available, "nothing to find");
        while (true) {
            CUW4_CHECK(list->first < pool.layout().num_segments(), "available chunks are lost");
            SegmentChunkPoolView segment{pool.segment_at(list->first)};
            // a segment that nobody uses is full: it has no chunks
            if (segment.size() == size && !segment.full()) {
                return segment;
            }
            list->first++;
        }
    }

    inline void PoolAllocatorView::take_portion_(DeferredList* list, SegmentChunkPoolView segment) {
        CUW4_ASSERT(!list->head, "there is something in the list");
        const uint32 portion = deferred_portion(list->limit);
        const ChunkList taken = segment.take_list(list->limit - portion, portion);
        list->head = taken.head;
        list->count = taken.count;
        list->taken += taken.count;
        list->available -= taken.count;
    }

    inline void PoolAllocatorView::drop_(DeferredList* list, uint32 count) {
        SegmentPoolView pool{list->pool};
        uint32 left = std::min(count, list->count);
        while (left > 0) {
            // neighbours in the list are often from one segment, they go back together
            void* head = list->head;
            CUW4_CHECK(head, "deferred chunks are lost");
            SegmentChunkPool* segment = pool.segment(head);
            void* tail = head;
            void* next = load_chunk_link(head);
            uint32 length = 1;
            while (length < left && next && pool.segment(next) == segment) {
                tail = next;
                next = load_chunk_link(next);
                length++;
            }
            list->head = next;
            list->count -= length;
            left -= length;
            SegmentChunkPoolView{segment}.put_list(head, tail, length);
            count_returned_(list, segment, length);
        }
    }

    inline void PoolAllocatorView::count_returned_(DeferredList* list, SegmentChunkPool* segment, uint32 count) {
        list->taken -= count;
        list->available += count;
        list->first = std::min(list->first, SegmentPoolView{list->pool}.index_(segment));
        if (SegmentChunkPoolView{segment}.empty() && !keeps_last_segment_(list)) {
            release_segment_(list, segment);
        }
    }

    inline void PoolAllocatorView::forget_(DeferredList* list) {
        SegmentPoolView pool{list->pool};
        const PoolSize size = size_(list);
        list->available += list->taken;
        list->head = nullptr;
        list->count = 0;
        list->taken = 0;
        bool keep = is_current_(list);
        uint32 index = pool.layout().first_segment();
        for (uint32 left = list->num_segments; left > 0; index++) {
            CUW4_CHECK(index < pool.layout().num_segments(), "a segment is lost");
            SegmentChunkPoolView segment{pool.segment_at(index)};
            if (!segment.in_use() || segment.size() != size) {
                continue;
            }
            left--;
            segment.reset();
            if (keep) {
                keep = false;
                list->first = index;
            } else {
                release_segment_(list, segment.segment);
            }
        }
    }

    inline DeferredList* PoolAllocatorView::acquire_segment_(PoolSize size) {
        for (ListEntry* entry = list_head(&pools->pools); entry;) {
            ListEntry* next = list_next(&pools->pools, entry);
            SegmentPoolView pool{cuw4_field_to_obj(entry, SegmentPool, list_entry)};
            SegmentChunkPool* segment = pool.acquire(size);
            if (pool.full()) {
                list_erase(entry);
            }
            if (segment) {
                DeferredList* list = list_(pool.pool, size);
                const uint32 index = pool.index_(segment);
                list->first = list->num_segments ? std::min(list->first, index) : index;
                list->num_segments++;
                list->available += SegmentChunkPoolView{segment}.capacity();
                return list;
            }
            entry = next;
        }
        return nullptr;
    }

    inline void PoolAllocatorView::release_segment_(DeferredList* list, SegmentChunkPool* segment) {
        SegmentPoolView pool{list->pool};
        const bool was_full = pool.full();
        list->num_segments--;
        list->available -= SegmentChunkPoolView{segment}.capacity();
        pool.release(segment);
        if (was_full && !pool.empty()) {
            list_push_head(&pools->pools, &pool.pool->list_entry);
        }
        if (!was_full && pool.empty()) {
            list_erase(&pool.pool->list_entry);
        }
    }

    inline PoolAllocatorView::Reclaimed PoolAllocatorView::reclaim(SegmentPool* pool) {
        Reclaimed result;
        SegmentPoolView view{pool};
        RetiredSegments retired = reclaim_segments(view);
        while (SegmentChunkPool* segment = retired.pop()) {
            CUW4_ASSERT(!view.empty(), "a segment pool with retired segments is not in use");
            SegmentChunkPoolView segment_view{segment};
            const PoolSize size = segment_view.size();
            const uint32 count = reclaim_chunks(segment_view);
            result.bytes += size.size() * count;

            DeferredList* list = list_(pool, size);
            count_returned_(list, segment, count);
            place_(list);
        }
        result.released = view.empty() ? pool : nullptr;
        return result;
    }

    template<class Release>
    void PoolAllocatorView::release_idle(Release&& release) {
        if (!std::exchange(pools->any_deferred, 0)) {
            return;
        }
        auto release_list = [&](DeferredList* list) {
            if (list->count < list->taken) {
                drop_(list, list->count);
            }
            place_(list);
            if (SegmentPoolView{list->pool}.empty()) {
                release(list->pool);
            }
        };
        for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
            DeferredList* current = std::exchange(pools->current[i], &pools->none);
            if (current != &pools->none) {
                release_list(current);
            }
            for (ListEntry* entry = list_head(&pools->listed[i]); entry;) {
                ListEntry* next = list_next(&pools->listed[i], entry);
                release_list(cuw4_field_to_obj(entry, DeferredList, list_entry));
                entry = next;
            }
        }
    }

    inline void PoolAllocatorView::unpoison_handles() {
        auto unpoison = [](DeferredList* list) {
            unpoison_memory(list, sizeof(DeferredList));
            SegmentPoolView{list->pool}.unpoison_handles();
        };
        for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
            if (pools->current[i] != &pools->none) {
                unpoison(pools->current[i]);
            }
            for (ListEntry* entry = list_head(&pools->listed[i]); entry; entry = list_next(&pools->listed[i], entry)) {
                unpoison(cuw4_field_to_obj(entry, DeferredList, list_entry));
            }
        }
        for (ListEntry* entry = list_head(&pools->pools); entry; entry = list_next(&pools->pools, entry)) {
            SegmentPoolView{cuw4_field_to_obj(entry, SegmentPool, list_entry)}.unpoison_handles();
        }
    }
}
