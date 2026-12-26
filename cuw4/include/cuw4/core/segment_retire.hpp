#pragma once

// How chunks that other threads free get back to a segment pool. This is the rest of the chain from retire_reclaim.hpp:
//
//     root (tla) <- segment pool <- chunk
//
// Segments are not a part of it: the pool has one list of retired chunks of all its segments and sizes. The owner finds the segment by the
// address of a chunk and the size in the handle of the segment. The size cannot change meanwhile: a retired chunk counts as used, so its
// segment is not empty.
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
//     bool finished = reclaim_chunks(pool, max_chunks, [&](SegmentChunkPool* segment, void* chunk) {
//         SegmentChunkPoolView{segment}.put(chunk);                            // then decide where the segment belongs
//     });
//
// * The list may be very long and its chunks are not in the cache of the owner, so a reclaim is limited. The rest stays in the pool and the
//   pool stays retired: the owner has to keep it and to continue later. Chunks that are retired meanwhile wait in the retire word.
// * The pool may become empty only with the last chunk. Then nobody can retire anything to it, so the reclaim is finished.
//   The memory of the pool may be used for something else only after that, not inside of the callback.
// * Links of retired chunks have a tag, links of free chunks of a segment do not. So the owner notices a chunk that it has already given back,
//   that is one that was freed twice: such a chunk makes a circle in the list or joins two lists.

#include "cuw4/core/retire_reclaim.hpp"
#include "cuw4/core/segment_pool.hpp"

namespace cuw4 {
    // link between retired chunks
    void store_retired_link(void* chunk, void* next);
    // aborts if the chunk is not retired
    void* load_retired_link(const void* chunk);

    // for RetireReclaimView::retire_ptr of a segment pool
    struct ChunkLinkOps {
        void set_next(void* chunk, void* next) const {
            store_retired_link(chunk, next);
        }
    };

    // Same as SegmentChunkPoolView::deallocate for other threads. If the result is not retired the caller has to retire the pool, otherwise
    // the pool must not be accessed anymore.
    [[nodiscard]] RetireReclaimPtr retire_chunk(SegmentPoolView pool, void* chunk, uint64 size, PoolSize pool_size);

    // Calls give_back(SegmentChunkPool*, void* chunk) for retired chunks, at most `max_chunks` times, and subtracts their number from it.
    // The pool must be retired. True if there is nothing left, the pool is not retired anymore then.
    template<class GiveBack>
    [[nodiscard]] bool reclaim_chunks(SegmentPoolView pool, uint64& max_chunks, GiveBack&& give_back);
}

#include "cuw4/core/segment_retire.impl.hpp"
