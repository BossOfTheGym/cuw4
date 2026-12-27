#pragma once

// Pool allocator: gives out chunks of segments, memory of a single allocation is reused. See segment_pool.hpp for the structure below it.
// Whoever uses it creates segment pools, finds the pool a pointer belongs to and releases the pools that are returned.
//
// * A segment is in the list of its size if and only if a part of its chunks is in use: 0 < num_used < capacity. So any segment of a list has
//   a chunk to give, and an allocation has to check only if the list is empty.
// * The allocation that takes the last chunk takes the segment out of the list, the next free brings it back.
// * An empty segment returns to its segment pool, then any size can use it. But one of every size is kept, otherwise a thread that allocates and
//   frees by turns would take a segment from the pool and give it back every time. It is outside of the list, its segment pool counts it as
//   used. It is taken when the list is empty. take_idle gives up those that are kept.
// * A segment pool is in the list of pools while it has free segments, a full one is in no list as well.
// * This variant does not sort anything: whatever comes back goes to the head, the first element is taken. The first segment pool may have no
//   place for the size, see SegmentPoolView::acquire, then the next ones are tried.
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
    // An empty segment that is kept, it is in no list.
    struct IdleSegment {
        explicit operator bool() const {
            return segment;
        }

        SegmentChunkPool* segment{}; // nullptr if there is none
        SegmentPool* pool{};         // means nothing if there is no segment
    };

    struct PoolAllocator {
        ListEntry segments[PoolSize::num_sizes]{};
        IdleSegment idle_segments[PoolSize::num_sizes]{};
        ListEntry pools{};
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
        // The list of the size is empty. Puts a new segment there, nullptr if no segment pool has one. The caller must take a chunk of it.
        CUW4_RARE_CALL static SegmentChunkPool* acquire_segment_(PoolAllocator* pools, PoolSize pool_size);
        // Something was given back to the segment: puts it where it belongs. Returns the segment pool if it is not needed anymore.
        CUW4_RARE_CALL static SegmentPool* place_segment_(PoolAllocator* pools, SegmentPool* pool, SegmentChunkPool* segment);

        // The segment is empty and in no list, it goes back to its segment pool. Returns the segment pool if it is not needed anymore.
        SegmentPool* release_segment_(SegmentPool* pool, SegmentChunkPool* segment);

        PoolAllocator* pools{};
    };
}

#include "cuw4/arena/pool_allocator.impl.hpp"
