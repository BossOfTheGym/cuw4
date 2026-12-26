#pragma once

#include <cstring>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/backoff.hpp"
#include "cuw4/base/bits.hpp"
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

    // Marks of a link between retired chunks. The last one has both and points to itself. So every marked link points into the segment, any
    // other value belongs to the program.
    inline constexpr uint64 retired_link_mark_ = 1;
    inline constexpr uint64 retired_end_marks_ = 3;
    static_assert(retired_end_marks_ == chunk_link_marks_ && conf_min_alignment > chunk_link_marks_);

    inline RetiredChunkList RetiredChunkList::from_data(uint64 data) {
        // | head | tail | count |, or | head + 1 | 0 | if it is not counted
        const auto count = (uint32)modpow2(data, number_bits);
        const uint64 numbers = divpow2(data, number_bits);
        if (count) {
            return {
                .empty = false,
                .counted = true,
                .head = (uint32)divpow2(numbers, number_bits),
                .tail = (uint32)modpow2(numbers, number_bits),
                .count = count,
            };
        }
        return numbers ? RetiredChunkList{.empty = false, .head = (uint32)numbers - 1} : RetiredChunkList{};
    }

    inline uint64 RetiredChunkList::data() const {
        if (empty) {
            return 0;
        }
        return mulpow2(counted ? mulpow2((uint64)head, number_bits) | tail : (uint64)head + 1, number_bits) | count;
    }

    inline RetiredChunkList RetiredChunkList::push(uint32 number, bool suspected) const {
        if (suspected || (!empty && !counted) || number > max_number || count == max_number) [[unlikely]] {
            return {.empty = false, .head = number};
        }
        return {.empty = false, .counted = true, .head = number, .tail = empty ? number : tail, .count = count + 1};
    }

    inline bool is_retired_link_(const SegmentRange& range, uint64 link) {
        return (link & retired_link_mark_) && link - (uint64)range.memory < range.end * range.size.size();
    }

    // Marks the chunk as retired and tells if it looked so before.
    inline bool mark_retired_(const SegmentRange& range, void* chunk) {
        using Link [[gnu::may_alias]] = uint64; // see load_chunk_link
        // an exchange: of two threads that free the same chunk at once one has to see the mark
        return is_retired_link_(range, __atomic_exchange_n((Link*)chunk, (uint64)chunk | retired_end_marks_, __ATOMIC_RELAXED));
    }

    // Which chunks were never used is known only to the owner thread, so all of them are considered to be used here.
    inline RetireReclaimPtr retire_chunk(SegmentPoolView pool, void* chunk, uint64 size, PoolSize pool_size) {
        SegmentChunkPool* segment = pool.segment(chunk);
        const SegmentRange& range = segment->shared_range;
        range.end_use(chunk, size, pool_size, range.end);

        const uint32 number = range.number(chunk);
        const bool suspected = mark_retired_(range, chunk);
        RetireReclaimPtr previous = RetireReclaimView{&segment->retired}.retire_update(SimpleBackoff{}, [&](uint64 data) {
            const auto list = RetiredChunkList::from_data(data);
            const uint64 link = list.empty
                ? (uint64)chunk | retired_end_marks_
                : (uint64)range.chunk(list.head) | retired_link_mark_;
            store_chunk_link(chunk, (void*)link);
            return list.push(number, suspected).data();
        });
        if (previous.retired()) {
            return previous;
        }
        return RetireReclaimView{&pool.pool->chunk.retired}.retire_ptr(segment, SimpleBackoff{}, SegmentRetireOps{});
    }

    inline RetiredSegments reclaim_segments(SegmentPoolView pool) {
        return {RetireReclaimView{&pool.pool->chunk.retired}.reclaim_reset().ptr<SegmentChunkPool>()};
    }

    // finds the tail and the count
    [[gnu::cold, gnu::noinline]] inline RetiredChunkList count_retired_(SegmentChunkPoolView segment, RetiredChunkList list) {
        const SegmentRange& range = segment.segment->range;
        const void* chunk = range.chunk(list.head);
        list.counted = true;
        list.count = 1;
        while (true) {
            uint64 link;
            unpoison_memory((void*)chunk, sizeof(link));
            std::memcpy(&link, chunk, sizeof(link));
            if (link == ((uint64)chunk | retired_end_marks_)) {
                break;
            }
            // a chunk that is freed twice makes a circle
            CUW4_CHECK(list.count < segment.num_used(), "more chunks are freed than allocated");
            CUW4_CHECK(is_retired_link_(range, link), "retired chunk was written to after its free");
            chunk = (void*)(link & ~chunk_link_marks_);
            list.count++;
        }
        list.tail = range.number(chunk);
        return list;
    }

    inline uint32 reclaim_chunks(SegmentChunkPoolView segment) {
        auto list = RetiredChunkList::from_data(RetireReclaimView{&segment.segment->retired}.reclaim_reset().data());
        CUW4_ASSERT(!list.empty, "nothing is retired");
        if (!list.counted) [[unlikely]] {
            list = count_retired_(segment, list);
        }
        const SegmentRange& range = segment.segment->range;
        segment.put_list(range.chunk(list.head), range.chunk(list.tail), list.count);
        return list.count;
    }
}
