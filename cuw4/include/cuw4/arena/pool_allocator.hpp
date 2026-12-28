#pragma once

// Pool allocator: gives out chunks of segments, memory of a single allocation is reused. See segment_pool.hpp for the structure below it.
// Whoever uses it creates segment pools, finds the pool a pointer belongs to and releases the pools that are returned.
//
// * A segment is in the list of its size while something in it is free. A full one leaves the list when an allocation comes across it, not
//   earlier, a free brings it back. So it does not go back and forth if a thread allocates and frees by turns.
// * Segment pools of a group have segments of one size, see PoolGroup. A segment pool is in the list of its group while it has free segments, a full one is in no list as well.
// * This variant does not sort anything: whatever comes back goes to the head, the first element is taken. The first segment pool may have no
//   place for the size, see SegmentPoolView::acquire, then the next ones are tried.
// * One empty segment of every size is kept, for the same reason: it stays in the list, at the end, and its segment pool counts it as used.
//   All other empty segments return to their pools at once. take_idle gives up those that are kept, then any size can use them.
//
// Threads: everything is called by the owner thread. Other threads use retire_chunk, see segment_retire.hpp.
//
// The lists contain terminators, so the allocator must not be moved.

#include "cuw4/base/list.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/pool_size.hpp"
#include "cuw4/core/segment_pool.hpp"

namespace cuw4 {
    // The last segment of a size that became empty. It may be in use again, but it cannot be released while it is here. If any segment of the
    // size is empty, it is this one.
    struct IdleSegment {
        // is there an empty segment
        explicit operator bool() const {
            return segment && SegmentChunkPoolView{segment}.empty();
        }

        SegmentChunkPool* segment{}; // may be nullptr
        SegmentPool* pool{};
    };

    struct PoolAllocator {
        ListEntry segments[PoolSize::num_sizes]{};
        IdleSegment idle_segments[PoolSize::num_sizes]{};
        ListEntry pools[PoolGroup::num_groups]{};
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

        // The segment pool is new, it becomes a part of the allocator. It must have a segment for the size (critical check).
        [[nodiscard]] void* allocate_from(SegmentPool* pool, uint64 size, PoolSize pool_size);

        // The segment pool must be a part of the allocator. Returns it if it is not needed anymore, otherwise nullptr.
        [[nodiscard]] SegmentPool* deallocate(SegmentPool* pool, void* chunk, uint64 size, PoolSize pool_size);

        // Same for everything that other threads have retired, the segment pool must be popped from RetiredChunks.
        [[nodiscard]] Reclaimed reclaim(SegmentPool* pool);

        // Gives up empty segments that are kept. Returns a segment pool that is not needed anymore, has to be repeated until there is none.
        [[nodiscard]] SegmentPool* take_idle();

        // asan: must be called when the allocator passes from one process to another, see segment_pool.hpp
        void unpoison_handles();

        explicit operator bool() const {
            return pools;
        }

        // Static for the same reason as ArenaAllocatorView::allocate_slow_.
        // The first segment of the size that is not full, it is in its list. nullptr if there is none.
        CUW4_RARE_CALL static SegmentChunkPool* find_segment_(PoolAllocator* pools, PoolSize pool_size);
        // Something was given back to the segment. Returns the segment pool if it is not needed anymore.
        CUW4_RARE_CALL static SegmentPool* place_segment_(PoolAllocator* pools, SegmentPool* pool, SegmentChunkPool* segment);

        // The segment is empty and in no list, it goes back to its segment pool. Returns the segment pool if it is not needed anymore.
        SegmentPool* release_segment_(SegmentPool* pool, SegmentChunkPool* segment);

        static constexpr uint32 never_wake_ = ~uint32{0};
#ifndef CUW4_EXP_WAKE
#define CUW4_EXP_WAKE 3
#endif
        // A segment that was full returns to its list when so many chunks are still in use.
        static uint32 sleep_bound_(const SegmentChunkPool* segment) {
            const uint32 capacity = segment->range.end - segment->range.first;
            const uint32 portion = capacity >> CUW4_EXP_WAKE;
            return capacity - (portion ? portion : 1);
        }

        PoolAllocator* pools{};
    };
}

#include "cuw4/arena/pool_allocator.impl.hpp"
