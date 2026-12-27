#pragma once

// Pool allocator: gives out chunks of segments, memory of a single allocation is reused. See segment_pool.hpp for the structure below it.
// Whoever uses it creates segment pools, finds the pool a pointer belongs to and releases the pools that are returned.
//
//     tla            current [size] ----.        listed [size] <-> list <-> list      (lists of other segment pools)
//                                       v
//     segment pool   | handles of segments | lists of deferred chunks, one per size | chunks ... |
//
// * A segment pool has a list of deferred chunks for every size. The owner thread frees into the list of the segment pool that the chunk
//   belongs to, and allocates from the list of the current segment pool of the size. The segment of a deferred chunk considers it to be in use
//   and is not written to, a free only reads its handle to verify the pointer.
// * The length of a list is limited, see deferred_limit. A free that reaches the limit gives a small portion back to the segments.
//   Those that were freed long ago go first: at the limit the whole list becomes old if there is no old one. An allocation that finds the list empty takes the free chunks of a segment: all of them at once if they fit into the list, this
//   takes no walk, otherwise a small portion. So the work of one operation does not depend on how much is freed, see deferred_portion.
// * Segments are in no list. The list of a size knows how many chunks its segments can give, `available`. If there are any the segment is
//   found by a look at the handles, they lie next to each other. The first one that has something is taken, so the last ones become empty.
// * If nothing of a size is in use by the program, everything else is in its list or in its segments. Then the segments are released at
//   once and the list is forgotten, whatever its length is. The current list keeps one segment, so that a thread that allocates and frees by turns
//   does not take it again and again.
// * Lists that can give something are linked in the allocator, except for the current one. A list that has nothing is in no list until
//   something is freed into it, then it goes first: its segment pool is almost full, the emptier ones have a chance to become empty. When the
//   current one has nothing left, the next one becomes current. If there is none, a new segment is taken from any segment pool that has a
//   free one.
// * A segment pool is in the list of pools while it has free segments, a full one is in no list. Nothing is sorted.
// * release_idle gives up everything that the program does not use.
//
// Threads: everything is called by the owner thread. Other threads use retire_chunk, see segment_retire.hpp. What they have freed goes to
// the segments directly.
//
// The lists contain terminators, so the allocator must not be moved.

#include <algorithm>

#include "cuw4/base/list.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/pool_size.hpp"
#include "cuw4/core/segment_pool.hpp"

namespace cuw4 {
    // A list never holds more than a half of a segment, 128 KiB by default: 4 chunks of 32 KiB, 128 of 1 KiB. The number is for sizes below
    // 256 bytes: the longer the list, the more segments its chunks keep from becoming empty.
    inline constexpr uint64 conf_max_deferred = 512;

    constexpr uint32 deferred_limit(PoolSize size, uint64 segment_size) {
        const uint64 count = (segment_size / 2 >> size.shift()) / (size.half() ? 3 : 1);
        return (uint32)std::clamp<uint64>(count, 2, conf_max_deferred);
    }

    // The greatest number of chunks that one operation walks through. Every chunk may be a cache miss, 32 of them take a few microseconds at most.
    inline constexpr uint32 conf_max_deferred_portion = 32;

    constexpr uint32 deferred_portion(uint32 limit) {
        return std::clamp<uint32>(limit / 4, 1, conf_max_deferred_portion);
    }

    // What a segment pool has for one size. It is in the memory of the segment pool, behind the handles.
    struct alignas(conf_cacheline) DeferredList {
        // Used by every operation.
        void* head{};
        uint32 count{};
        uint32 threshold{};     // a free that makes the list so long has something else to do, see settle_
        SegmentPool* pool{};

        void* old{};            // chunks that go back to the segments next, see drop_
        ListEntry list_entry{};
        uint32 taken{};         // chunks that segments consider to be in use: deferred ones and those that the program or other threads have
        uint32 available{};     // chunks that segments can give
        uint32 num_segments{};  // of this size
        uint32 first{};         // all segments of the size before this one are full
    };

    static_assert(sizeof(DeferredList) == conf_cacheline);

    struct DeferredLists {
        DeferredList lists[PoolSize::num_sizes]{};
    };

    struct PoolAllocator {
        // what a segment pool must have behind the handles, see SegmentPoolConfig
        static constexpr uint64 reserved_size = sizeof(DeferredLists);

        DeferredList* current[PoolSize::num_sizes]{}; // `none` if there is no list
        ListEntry listed[PoolSize::num_sizes]{};
        ListEntry pools{};
        uint32 any_deferred{};                        // may be raised although there is nothing in the lists
        DeferredList none{};                          // always empty
    };

    struct PoolAllocatorView {
        struct Reclaimed {
            SegmentPool* released{}; // not needed anymore, nullptr if it still is
            uint64 bytes{};          // chunks that were given back
        };

        static PoolAllocatorView create(Memory memory);

        // pool_size is what the request leads to, see PoolConfig::find. The size is the one that was requested.

        // nullptr if a new segment pool is needed
        [[nodiscard]] void* allocate(uint64 size, PoolSize pool_size);

        // The segment pool is new, it becomes a part of the allocator. It must have PoolAllocator::reserved_size and a segment for the size
        // (critical check).
        [[nodiscard]] void* allocate_from(SegmentPool* pool, uint64 size, PoolSize pool_size);

        // The segment pool must be a part of the allocator. Returns it if it is not needed anymore, otherwise nullptr.
        [[nodiscard]] SegmentPool* deallocate(SegmentPool* pool, void* chunk, uint64 size, PoolSize pool_size);

        // Same for everything that other threads have retired, the segment pool must be popped from RetiredChunks.
        [[nodiscard]] Reclaimed reclaim(SegmentPool* pool);

        // Gives back all deferred chunks and empty segments. Calls release(SegmentPool*) for every segment pool that is not needed anymore. The
        // time is proportional to the number of deferred chunks, there are none if nothing was allocated or freed by the owner since the last call.
        template<class Release>
        void release_idle(Release&& release);

        // asan: must be called when the allocator passes from one process to another, see segment_pool.hpp
        void unpoison_handles();

        explicit operator bool() const {
            return pools;
        }

        static DeferredList* list_(SegmentPool* pool, PoolSize size) {
            DeferredList* list = &((DeferredLists*)pool->reserved)->lists[size.index];
            unpoison_memory(list, sizeof(DeferredList));
            return list;
        }

        static PoolSize size_(const DeferredList* list) {
            return {(uint8)(list - ((DeferredLists*)list->pool->reserved)->lists)};
        }

        static uint32 limit_(const DeferredList* list) {
            return deferred_limit(size_(list), list->pool->layout.segment_size());
        }

        bool is_current_(const DeferredList* list) const {
            return pools->current[size_(list).index] == list;
        }

        // The current list keeps its last segment even if it is empty.
        bool keeps_last_segment_(const DeferredList* list) const {
            return list->num_segments == 1 && is_current_(list);
        }

        // Static for the same reason as ArenaAllocatorView::allocate_slow_.
        // Makes a list that is not empty the current one. nullptr if a new segment pool is needed.
        CUW4_RARE_CALL static DeferredList* refill_(PoolAllocator* pools, PoolSize size);
        static DeferredList* refill_slow_(PoolAllocator* pools, PoolSize size);
        // A chunk was put to the list and its length has reached the threshold. Returns the segment pool if it is not needed anymore.
        CUW4_RARE_CALL static SegmentPool* settle_(PoolAllocator* pools, DeferredList* list);

        // Finds the place of a list after its numbers have changed: releases the segments if nothing is in use, links the list, sets
        // the threshold.
        void place_(DeferredList* list);
        void set_threshold_(DeferredList* list);
        static void set_current_threshold_(DeferredList* list);

        // the first segment that can give something, there must be available chunks
        static SegmentChunkPoolView find_segment_(DeferredList* list);
        // moves chunks from the segment to the list, which must be empty
        static void take_portion_(DeferredList* list, SegmentChunkPoolView segment);
        // Gives chunks back to their segments, old ones first. If there are none, all that are in the list become old.
        void drop_(DeferredList* list, uint32 count);
        // the segment has got so many of its chunks back, it is released if it became empty
        void count_returned_(DeferredList* list, SegmentChunkPool* segment, uint32 count);
        // Nothing is in use by the program: releases all segments, or all but one if the list is the current one.
        void forget_(DeferredList* list);

        // nullptr if no segment pool has a free segment for the size
        DeferredList* acquire_segment_(PoolSize size);
        // the segment is empty
        void release_segment_(DeferredList* list, SegmentChunkPool* segment);

        PoolAllocator* pools{};
    };
}

#include "cuw4/arena/pool_allocator.impl.hpp"
