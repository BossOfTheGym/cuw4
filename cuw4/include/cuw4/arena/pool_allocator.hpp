#pragma once

// Pool allocator: gives out chunks of segments, memory of a single allocation is reused. See segment_pool.hpp for the structure below it.
// Whoever uses it creates segment pools, finds the pool a pointer belongs to and releases the pools that are returned.
//
// * A segment is in the list of its size while something in it is free. A full one is in no list, a free brings it back.
// * A segment pool is in the list of pools while it has free segments, a full one is in no list as well.
// * This variant does not sort anything: whatever comes back goes to the head, the first element is taken. The first segment pool may have no
//   place for the size, see SegmentPoolView::acquire, then the next ones are tried.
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
#include "cuw4/base/memory.hpp"
#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/pool_size.hpp"
#include "cuw4/core/segment_pool.hpp"

namespace cuw4 {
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
            bool finished{};         // false: the segment pool is still retired and has to be reclaimed again
        };

        static PoolAllocatorView create(Memory memory);

        // pool_size is what the request leads to, see PoolConfig::find. The size is the one that was requested.

        // nullptr if a new segment pool is needed
        [[nodiscard]] void* allocate(uint64 size, PoolSize pool_size);

        // The segment pool is new, it becomes a part of the allocator. It must have a segment for the size (critical check).
        [[nodiscard]] void* allocate_from(SegmentPool* pool, uint64 size, PoolSize pool_size);

        // The segment pool must be a part of the allocator. Returns it if it is not needed anymore, otherwise nullptr.
        [[nodiscard]] SegmentPool* deallocate(SegmentPool* pool, void* chunk, uint64 size, PoolSize pool_size);

        // Same for chunks that other threads have retired, the segment pool must be popped from RetiredChunks. The number of chunks is limited
        // and subtracted from the limit.
        [[nodiscard]] Reclaimed reclaim(SegmentPool* pool, uint64& max_chunks);

        // Gives up what is cached. Returns a segment pool that is not needed anymore, has to be repeated until there is none.
        [[nodiscard]] SegmentPool* take_idle();

        // asan: must be called when the allocator passes from one process to another, see segment_pool.hpp
        void unpoison_handles();

        explicit operator bool() const {
            return pools;
        }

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
