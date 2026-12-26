#pragma once

#include <atomic>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/backoff.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/core/segment_retire.hpp"

namespace cuw4 {
    // chunks are aligned at least to conf_min_alignment
    inline constexpr uint64 retired_link_tag_ = 1;

    inline void store_retired_link(void* chunk, void* next) {
        store_chunk_link(chunk, (void*)((uint64)next | retired_link_tag_));
    }

    inline void* load_retired_link(const void* chunk) {
        const auto link = (uint64)load_chunk_link(chunk);
        CUW4_CHECK(link & retired_link_tag_, "more chunks are freed than allocated: a chunk was freed twice or written to after its free");
        return (void*)(link & ~retired_link_tag_);
    }

    // Which chunks were never used is known only to the owner thread, so all of them are considered to be used here.
    inline RetireReclaimPtr retire_chunk(SegmentPoolView pool, void* chunk, uint64 size, PoolSize pool_size) {
        const SegmentRange& range = pool.segment(chunk)->shared_range;
        range.end_use(chunk, size, pool_size, range.end);
        // The first write to a chunk is often a cache miss, and a locked operation waits for it. It must not happen between the read of the
        // word and the CAS: all threads that free into this pool compete for the word, it would always be changed meanwhile.
        (void)std::atomic_ref{*(uint64*)chunk}.exchange(retired_link_tag_, std::memory_order_relaxed);
        return RetireReclaimView{&pool.pool->chunk.retired}.retire_ptr(chunk, SimpleBackoff{}, ChunkLinkOps{});
    }

    template<class GiveBack>
    bool reclaim_chunks(SegmentPoolView view, uint64& max_chunks, GiveBack&& give_back) {
        SegmentPool* pool = view.pool;
        RetireReclaimView retired{&pool->chunk.retired};
        do {
            if (!pool->postponed) {
                pool->postponed = retired.reclaim().ptr();
            }
            // copies: other threads write to this cacheline all the time
            void* const memory = pool->memory;
            const SegmentLayout layout = pool->layout;
            while (void* chunk = pool->postponed) {
                if (!max_chunks) {
                    return false;
                }
                max_chunks--;
                // a link that the program has written over leads anywhere
                CUW4_CHECK((uint64)subptr(chunk, memory) < layout.chunk_size, "list of retired chunks is broken");
                // must be read first: the link belongs to the segment afterwards
                pool->postponed = load_retired_link(chunk);
                give_back(SegmentPoolView::find_segment_(memory, layout, chunk), chunk);
            }
            // the flag was raised all the time, so chunks retired meanwhile are in the word and nobody else takes care of them
        } while (!retired.try_reset());
        return true;
    }
}
