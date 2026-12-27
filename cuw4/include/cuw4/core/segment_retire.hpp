#pragma once

// How chunks that other threads free get back to a segment pool. This is the rest of the chain from retire_reclaim.hpp:
//
//     root (tla) <- segment pool <- segment <- chunk
//
// Any thread that is not the owner thread:
//
//     auto* owner = pool.header().owner<Owner>();                              // the pool may be gone right after retire
//     if (!retire_chunk(pool, ptr, size, pool_size).retired()) {
//         (void)owner->root.retire_ptr(pool.pool, SimpleBackoff{}, ChunkRetireOps{});
//     }
//
// The owner thread, for a pool popped from RetiredChunks:
//
//     RetiredSegments segments = reclaim_segments(pool);
//     while (SegmentChunkPool* segment = segments.pop()) {
//         uint32 count = reclaim_chunks({segment});                            // then decide where the segment belongs
//     }
//
// * The list of segments is processed completely before the pool is released. Its segments are in use until their chunks are reclaimed, so
//   the pool cannot become empty earlier.
// * The word of a segment holds not only the first chunk of the list but also the last one and their number, so the owner puts the whole
//   list before the free chunks of the segment and does not walk through it. The time of a reclaim is proportional to the number of segments.
// * A chunk that is retired twice makes a circle, then the number is wrong. So links of retired chunks are marked, and an allocation removes the
//   mark. If a thread finds it where the program should have its data nobody relies on the number anymore: the owner walks through the list,
//   which has an end or too many chunks. Data of the program that looks like a mark just takes the time of a walk.

#include "cuw4/core/retire_reclaim.hpp"
#include "cuw4/core/segment_pool.hpp"

namespace cuw4 {
    // Retired chunks of a segment, they are the data of its word. Chunks are numbers, see SegmentRange.
    struct RetiredChunkList {
        // Enough for segments of 64 MiB. In bigger ones the owner may have to walk through the list.
        static constexpr uint64 number_bits = 21;
        static constexpr uint32 max_number = (1 << number_bits) - 1;

        static RetiredChunkList from_data(uint64 data);
        uint64 data() const;

        // The list with one more chunk at the head. It is not counted anymore if the chunk is suspected to be there already or if a number
        // does not fit.
        RetiredChunkList push(uint32 number, bool suspected) const;

        bool empty{true};
        bool counted{};  // are the tail and the count known
        uint32 head{};
        uint32 tail{};
        uint32 count{};
    };

    // for RetireReclaimView::retire_ptr of a segment pool
    struct SegmentRetireOps {
        void set_next(void* segment, void* next) const {
            ((SegmentChunkPool*)segment)->next_retired = (SegmentChunkPool*)next;
        }
    };

    // List taken from a segment pool by reclaim. Private to the owner thread.
    struct RetiredSegments {
        // Returns an unlinked segment, so it is safe to reclaim it. nullptr if the list is empty.
        SegmentChunkPool* pop();

        SegmentChunkPool* head{};
    };

    // Same as SegmentChunkPoolView::deallocate for other threads. If the result is not retired the caller has to retire the pool, otherwise
    // the pool must not be accessed anymore.
    [[nodiscard]] RetireReclaimPtr retire_chunk(SegmentPoolView pool, void* chunk, uint64 size, PoolSize pool_size);

    // the pool must be retired
    [[nodiscard]] RetiredSegments reclaim_segments(SegmentPoolView pool);
    // gives retired chunks back to the segment, returns their number
    uint32 reclaim_chunks(SegmentChunkPoolView segment);
}

#include "cuw4/core/segment_retire.impl.hpp"
