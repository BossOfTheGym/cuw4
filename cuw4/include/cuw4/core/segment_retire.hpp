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
// * The time of a reclaim is proportional to the number of chunks: the owner counts them and needs the last one. It only reads them.

#include "cuw4/core/retire_reclaim.hpp"
#include "cuw4/core/segment_pool.hpp"

namespace cuw4 {
    // for RetireReclaimView::retire_ptr of a segment
    struct ChunkLinkOps {
        void set_next(void* chunk, void* next) const {
            store_chunk_link(chunk, next);
        }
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
