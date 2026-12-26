#pragma once

#include "cuw4/base/assert.hpp"
#include "cuw4/base/backoff.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/segment_retire.hpp"

namespace cuw4 {
    inline SegmentChunkPool* RetiredSegments::pop() {
        SegmentChunkPool* segment = head;
        if (segment) {
            unpoison_memory(segment, sizeof(SegmentChunkPool));
            head = segment->next_retired;
            segment->next_retired = nullptr;
        }
        return segment;
    }

    // Which chunks were never used is known only to the owner thread, so all of them are considered to be used here.
    inline RetireReclaimPtr retire_chunk(SegmentPoolView pool, void* chunk, uint64 size, PoolSize pool_size) {
        SegmentChunkPool* segment = pool.segment(chunk);
        const SegmentRange& range = segment->shared_range;
        range.end_use(chunk, size, pool_size, range.end);

        RetireReclaimPtr previous = RetireReclaimView{&segment->retired}.retire_ptr(chunk, SimpleBackoff{}, ChunkLinkOps{});
        if (previous.retired()) {
            return previous;
        }
        return RetireReclaimView{&pool.pool->chunk.retired}.retire_ptr(segment, SimpleBackoff{}, SegmentRetireOps{});
    }

    inline RetiredSegments reclaim_segments(SegmentPoolView pool) {
        return {RetireReclaimView{&pool.pool->chunk.retired}.reclaim_reset().ptr<SegmentChunkPool>()};
    }

    inline uint32 reclaim_chunks(SegmentChunkPoolView segment) {
        void* head = RetireReclaimView{&segment.segment->retired}.reclaim_reset().ptr();
        CUW4_ASSERT(head, "nothing is retired");
        void* tail = head;
        uint32 count = 1;
        while (void* next = load_chunk_link(tail)) {
            // a chunk that is freed twice makes a circle
            CUW4_CHECK(count < segment.num_used(), "more chunks are freed than allocated");
            tail = next;
            count++;
        }
        segment.put_list(head, tail, count);
        return count;
    }
}
