#pragma once

#include <bit>
#include <cstring>
#include <new>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/segment_chunk_pool.hpp"

namespace cuw4 {
    // chunks are aligned at least to conf_min_alignment, so the lowest bits of a link are free, see segment_retire.hpp
    inline constexpr uint64 chunk_link_marks_ = 3;

    // memcpy: accesses of the program to the same memory have other types, the compiler must not reorder them with these ones

    inline void* load_chunk_link(const void* chunk) {
        void* next;
        unpoison_memory((void*)chunk, sizeof(next));
        std::memcpy(&next, chunk, sizeof(next));
        return (void*)((uint64)next & ~chunk_link_marks_);
    }

    inline void store_chunk_link(void* chunk, void* next) {
        unpoison_memory(chunk, sizeof(next));
        std::memcpy(chunk, &next, sizeof(next));
    }

    // clang would keep the view in memory if it were made by the caller.

    CUW4_RARE_CALL inline void record_alloc_(void* memory, AllocRecord* records, void* chunk, uint64 size) {
        AllocShadowView{memory, records}.record_alloc(chunk, size);
    }

    CUW4_RARE_CALL inline void record_free_(void* memory, AllocRecord* records, void* chunk, uint64 size) {
        AllocShadowView{memory, records}.record_free(chunk, size);
    }

    // Division by d * 2^s, d is odd: if n is a multiple the product n * d^-1 modulo 2^32 is n / d and the rotation gives the quotient.
    // Both operations are bijections and quotients of all multiples take the numbers up to (2^32 - 1) / (d * 2^s), so anything else gives
    // a greater number. A segment has less than 2^32 bytes, so it is greater than the number of any chunk.
    inline uint32 SegmentRange::number(const void* ptr) const {
        return std::rotr((uint32)subptr(ptr, memory) * inverse, shift);
    }

    inline void* SegmentRange::chunk(uint32 number) const {
        return advance_ptr(memory, number * size.size());
    }

    inline void SegmentRange::begin_use(void* chunk, uint64 requested_size) const {
        CUW4_ASSERT(requested_size && requested_size <= size.size(), "size does not fit into a chunk");
        if (records) [[unlikely]] {
            record_alloc_(memory, records, chunk, requested_size);
        }
        poison_memory(chunk, sizeof(void*)); // the link, a request may be smaller
        unpoison_memory(chunk, requested_size);
    }

    inline void SegmentRange::end_use(void* chunk, uint64 requested_size, PoolSize pool_size, uint32 bound) const {
        // a number less than the first one gives a huge value
        CUW4_CHECK(number(chunk) - first < bound - first, "invalid free: there is no allocation of a pool at this address");
        CUW4_CHECK(pool_size == size, "invalid free: memory was allocated with another size or alignment");
        if (records) [[unlikely]] {
            record_free_(memory, records, chunk, requested_size);
        }
        poison_memory(chunk, size.size());
        unpoison_memory(chunk, sizeof(void*));
    }

    inline SegmentChunkPoolView SegmentChunkPoolView::create(Memory handle, const SegmentChunkPoolConfig& config) {
        const PoolSize size = config.size;
        if (CUW4_FAILS(handle.fits<SegmentChunkPool>(), "invalid handle memory") ||
            CUW4_FAILS(size, "invalid size of chunks") ||
            CUW4_FAILS(config.memory && is_aligned(config.memory, size.alignment()), "invalid memory of a segment") ||
            CUW4_FAILS(config.first < config.end, "segment has no chunks") ||
            CUW4_FAILS(config.end <= intpow2(conf_max_chunk_size_log2) / size.size(), "segment is too big") ||
            CUW4_FAILS(
                !config.shadow || config.shadow.fits(alloc_shadow_size(config.end * size.size()), alignof(AllocRecord)),
                "invalid memory of the allocation shadow"
            )
        ) {
            return {};
        }

        poison_memory(advance_ptr(config.memory, config.first * size.size()), (config.end - config.first) * size.size());
        auto* segment = new (handle.ptr) SegmentChunkPool{};
        segment->top = config.first;
        segment->range = {
            .memory = config.memory,
            .records = (AllocRecord*)config.shadow.ptr,
            .first = config.first,
            .end = config.end,
            .inverse = size.half() ? 0xaaaaaaab : 1,
            .shift = (uint8)size.shift(),
            .size = size,
        };
        segment->shared_range = segment->range;
#ifdef CUW4_EXP_BITS
        CUW4_CHECK(config.end <= 512, "too many chunks for the bits");
        segment->top = 0;
        for (uint32 i = config.first; i < config.end; i++) {
            segment->bits[i / 64] |= uint64{1} << i % 64;
            segment->top |= uint32{1} << i / 64;
        }
#endif
        return {segment};
    }

#ifdef CUW4_EXP_BITS
    [[gnu::always_inline]] inline void* SegmentChunkPoolView::take() {
        void* chunk;
#ifdef CUW4_EXP_WORD
        if (!segment->word && segment->top) [[unlikely]] {
            const uint32 index = (uint32)std::countr_zero(segment->top);
            segment->top &= segment->top - 1;
            segment->word = segment->bits[index];
            segment->bits[index] = 0;
            segment->word_memory = segment->range.chunk(index * 64);
        }
        if (const uint64 word = segment->word) [[likely]] {
            segment->word = word & (word - 1);
            chunk = advance_ptr(segment->word_memory, (uint64)std::countr_zero(word) * segment->range.size.size());
        } else
#else
        if (segment->top) [[likely]] {
            const uint32 index = (uint32)std::countr_zero(segment->top);
            const uint64 word = segment->bits[index];
            const uint64 rest = word & (word - 1);
            segment->bits[index] = rest;
            segment->top ^= (uint32)!rest << index;
            chunk = segment->range.chunk(index * 64 + (uint32)std::countr_zero(word));
        } else
#endif
        if (segment->free) {
            chunk = segment->free;
            segment->free = load_chunk_link(chunk);
            __builtin_prefetch(segment->free, 1);
            store_chunk_link(chunk, nullptr);
        } else {
            return nullptr;
        }
        segment->num_used++;
        return chunk;
    }

    [[gnu::always_inline]] inline void SegmentChunkPoolView::put(void* chunk) {
        const uint32 number = segment->range.number(chunk);
        const uint64 word = segment->bits[number / 64];
        CUW4_CHECK(!(word >> number % 64 & 1), "double free");
        segment->bits[number / 64] = word | uint64{1} << number % 64;
        segment->top |= uint32{1} << number / 64;
        segment->num_used--;
    }
#else
    // always_inline: otherwise the view is passed through memory
    [[gnu::always_inline]] inline void* SegmentChunkPoolView::take() {
        void* chunk = segment->free;
        if (chunk) [[likely]] {
            segment->free = load_chunk_link(chunk);
            // the next allocation reads its link and the program writes to it, often it is still in the cache of the thread that has freed it
            __builtin_prefetch(segment->free, 1);
            // the program may leave the memory as it is, then the mark of a retired chunk would still be there when it is freed again
            store_chunk_link(chunk, nullptr);
        } else if (segment->top < segment->range.end) {
            chunk = segment->range.chunk(segment->top);
            segment->top++;
        } else {
            return nullptr;
        }
        segment->num_used++;
        return chunk;
    }

    inline void SegmentChunkPoolView::put(void* chunk) {
        put_list(chunk, chunk, 1);
    }

#endif

    inline void SegmentChunkPoolView::put_list(void* head, void* tail, uint32 count) {
        CUW4_CHECK(count <= segment->num_used, "more chunks are freed than allocated");
        store_chunk_link(tail, segment->free);
        segment->free = head;
        segment->num_used -= count;
    }

    inline void* SegmentChunkPoolView::allocate(uint64 size) {
        void* chunk = take();
        if (chunk) [[likely]] {
            begin_use(chunk, size);
        }
        return chunk;
    }

    inline void SegmentChunkPoolView::deallocate(void* chunk, uint64 size, PoolSize pool_size) {
        end_use(chunk, size, pool_size);
        put(chunk);
    }
}
