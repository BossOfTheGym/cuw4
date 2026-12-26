#pragma once

#include <cstring>
#include <new>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/segment_pool.hpp"

namespace cuw4 {
    inline SegmentPoolView SegmentPoolView::create(Memory handle, const SegmentPoolConfig& config) {
        constexpr uint64 max_size = intpow2(conf_max_chunk_size_log2);
        if (CUW4_FAILS(handle.fits<SegmentPool>(), "invalid handle memory") ||
            CUW4_FAILS(config.owner && is_aligned(config.owner, conf_owner_alignment), "invalid owner") ||
            CUW4_FAILS(config.type < ChunkHeader::num_types, "invalid type") ||
            CUW4_FAILS(
                config.memory_size <= max_size && config.segment_size_log2 <= conf_max_chunk_size_log2 && config.reserved_size <= max_size,
                "segment pool is too big"
            )
        ) {
            return {};
        }
        const SegmentLayout layout{
            .chunk_size = (uint32)config.memory_size,
            .segment_size_log2 = (uint32)config.segment_size_log2,
            .reserved_size = (uint32)config.reserved_size,
        };
        if (CUW4_FAILS(layout.valid(), "invalid layout of segments") ||
            CUW4_FAILS(config.memory && is_aligned(config.memory, layout.segment_size()), "invalid memory of a segment pool")) {
            return {};
        }

        AllocShadowView shadow;
        if (config.shadow) {
            shadow = AllocShadowView::create({config.memory, config.memory_size}, config.shadow);
            if (!shadow) {
                return {};
            }
        }

        // the previous user of the memory may have left it poisoned
        const uint64 taken_size = layout.taken_size();
        unpoison_memory(config.memory, taken_size);
        poison_memory(advance_ptr(config.memory, taken_size), config.memory_size - taken_size);
        std::memset(config.memory, 0, layout.handles_size());

        auto* pool = new (handle.ptr) SegmentPool{};
        pool->chunk.header = ChunkHeader::create(config.owner, config.type);
        pool->memory = config.memory;
        pool->records = shadow.records;
        pool->layout = layout;
        pool->top = layout.first_segment();
        list_init(&pool->free);
        return {pool};
    }

    inline SegmentChunkPool* SegmentPoolView::find_(PoolSize size) {
        // this and the next loop skip at most one segment, see segment_layout.hpp
        for (ListEntry* entry = list_head(&pool->free); entry; entry = list_next(&pool->free, entry)) {
            auto* segment = cuw4_field_to_obj(entry, SegmentChunkPool, list_entry);
            if (pool->layout.fits(index_(segment), size)) {
                list_erase(entry);
                return segment;
            }
        }
        while (pool->top < pool->layout.num_segments()) {
            const uint32 index = pool->top++;
            if (pool->layout.fits(index, size)) {
                return segment_(index);
            }
            list_push_tail(&pool->free, &segment_(index)->list_entry);
        }
        return nullptr;
    }

    inline SegmentChunkPool* SegmentPoolView::acquire(PoolSize size) {
        SegmentChunkPool* segment = find_(size);
        if (segment) {
            start_(segment, size);
            pool->num_used++;
        }
        return segment;
    }

    inline bool SegmentPoolView::change_size(SegmentChunkPool* segment, PoolSize size) {
        CUW4_CHECK(SegmentChunkPoolView{segment}.empty(), "segment that is in use cannot get another size");
        if (!pool->layout.fits(index_(segment), size)) {
            return false;
        }
        start_(segment, size);
        return true;
    }

    inline void SegmentPoolView::start_(SegmentChunkPool* segment, PoolSize size) {
        const SegmentLayout& layout = pool->layout;
        const uint32 index = index_(segment);
        const uint64 offset = index * layout.segment_size();
        SegmentChunkPoolView view = SegmentChunkPoolView::create(Memory::from(segment), {
            .memory = advance_ptr(pool->memory, offset),
            .shadow = pool->records
                ? Memory::from(pool->records + offset / conf_min_alignment, alloc_shadow_size(layout.segment_size()))
                : Memory{},
            .size = size,
            .first = layout.first_chunk(index, size),
            .end = layout.end_chunk(size),
        });
        CUW4_CHECK(view, "cannot use a segment");
    }

    inline void SegmentPoolView::release(SegmentChunkPool* segment) {
        CUW4_CHECK(SegmentChunkPoolView{segment}.empty(), "release of a segment that is in use");
        CUW4_ASSERT(pool->num_used, "the segment is already released");
        CUW4_ASSERT(
            pool->num_used > 1 || !(pool->postponed || RetireReclaimView{&pool->chunk.retired}.any_retired()),
            "more chunks are freed than allocated"
        );
        *segment = {};
        list_push_head(&pool->free, &segment->list_entry);
        pool->num_used--;
    }
}
