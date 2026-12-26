#pragma once

// Pool allocator: gives out chunks of segments, memory of a single allocation is reused. See segment_pool.hpp for the structure below it.
// Whoever uses it creates segment pools, finds the pool a pointer belongs to and releases the pools that are returned.
//
// * A segment is in the list of its size while something in it is free. A full one is in no list, a free brings it back.
// * A segment pool is in the list of pools while it has free segments, a full one is in no list as well.
// * The first element of a list is taken. The first segment pool may have no place for the size, see SegmentPoolView::acquire, then the next ones
//   are tried. A segment pool that comes back goes to the head.
// * The list of a size consists of ranges, a range is all segments of one segment pool in this list. The aim is that allocations use few
//   segment pools at a time, so that the others become empty and give their chunks of the rca back. The segment pool keeps the head and the
//   tail of its range for every size behind the handles of its segments.
//
//       segments of a size:   [ 5 2 7 ] [ 1 ] [ 4 0 ]
//                               pool A    B      C
//
//   A segment that comes back goes to the head of its range, wherever the range is. A new range goes to the head of the list if its segment pool
//   is hot, otherwise to the tail, and stays there. A segment pool is hot if it is not going to become empty soon: all of its segments are in use, or
//   it is the first one in the list of pools, so new segments are taken from it. The others have already lost a segment, they have to wait.
// * Cache: one chunk and one empty segment of every size. So neither segments nor segment pools go back and forth if a thread allocates and
//   frees by turns, or allocates what other threads free.
//   The chunk is freed for the allocation shadow, but its segment counts it as used. Only the owner thread puts chunks there, and only if the
//   segment is full or this is its last used chunk: otherwise nothing but the list of free chunks changes anyway.
//   The segment is empty, but its segment pool counts it as used. It gets another size before a new segment pool is needed.
//
// Threads: everything is called by the owner thread. Other threads use retire_chunk, see segment_retire.hpp.
//
// The lists contain terminators, so the allocator must not be moved.

#include "cuw4/base/list.hpp"
#include "cuw4/base/list_internal.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/pool_size.hpp"
#include "cuw4/core/segment_pool.hpp"

namespace cuw4 {
    // Is in the reserved place of every segment pool of the allocator, used by the owner thread only.
    struct SegmentRanges {
        ListRange ranges[PoolSize::num_sizes]{};
    };

    struct CachedChunk {
        void* chunk{}; // nullptr if there is none
        SegmentChunkPool* segment{};
        SegmentPool* pool{};
    };

    struct CachedSegment {
        SegmentChunkPool* segment{}; // nullptr if there is none
        SegmentPool* pool{};
    };

    struct PoolAllocator {
        CachedChunk cached_chunks[PoolSize::num_sizes]{};
        ListEntry segments[PoolSize::num_sizes]{};
        ListEntry pools{};
        CachedSegment cached_segments[PoolSize::num_sizes]{};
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

        // The segment pool is new, it becomes a part of the allocator. It must have a segment for the size and a reserved place for
        // SegmentRanges (critical checks).
        [[nodiscard]] void* allocate_from(SegmentPool* pool, uint64 size, PoolSize pool_size);

        // The segment pool must be a part of the allocator. Returns it if it is not needed anymore, otherwise nullptr.
        [[nodiscard]] SegmentPool* deallocate(SegmentPool* pool, void* chunk, uint64 size, PoolSize pool_size);

        // Same for everything that other threads have retired, the segment pool must be popped from RetiredChunks.
        [[nodiscard]] Reclaimed reclaim(SegmentPool* pool);

        // Gives up what is cached. Returns a segment pool that is not needed anymore, has to be repeated until there is none.
        [[nodiscard]] SegmentPool* take_idle();

        // asan: must be called when the allocator passes from one process to another, see segment_pool.hpp
        void unpoison_handles();

        explicit operator bool() const {
            return pools;
        }

        // range of the segment pool in the list of the size of the segment, the one that the segment is or has to be in
        static ListRange& range_(SegmentChunkPool* segment);
        // Puts the segment into the list of its size, next to others of its segment pool.
        static void insert_segment_(PoolAllocator* pools, SegmentChunkPool* segment);
        // see the top of the file
        static bool hot_(PoolAllocator* pools, SegmentPool* pool);
        static void erase_segment_(SegmentChunkPool* segment);

        // Static for the same reason as ArenaAllocatorView::allocate_slow_.
        // Puts a segment for the size into its list, nullptr if there is none.
        static SegmentChunkPool* add_segment_(PoolAllocator* pools, PoolSize pool_size);
        // Something was given back to the segment. Returns the segment pool if it is not needed anymore.
        static SegmentPool* place_segment_(PoolAllocator* pools, SegmentPool* pool, SegmentChunkPool* segment, bool was_full);

        SegmentPool* put_(SegmentPool* pool, SegmentChunkPool* segment, void* chunk);
        // The segment is empty and in no list, it goes back to its segment pool. Returns the segment pool if it is not needed anymore.
        SegmentPool* release_segment_(SegmentPool* pool, SegmentChunkPool* segment);

        PoolAllocator* pools{};
    };
}

#include "cuw4/arena/pool_allocator.impl.hpp"
