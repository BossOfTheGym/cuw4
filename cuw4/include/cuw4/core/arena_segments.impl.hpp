#pragma once

#include <new>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/arena_segments.hpp"

namespace cuw4 {
    inline ArenaSegmentsView ArenaSegmentsView::create(Memory handle, const ArenaSegmentsConfig& config) {
        if (CUW4_FAILS(handle.fits<ArenaSegments>(), "invalid handle memory") ||
            CUW4_FAILS(config.owner && is_aligned(config.owner, conf_owner_alignment), "invalid owner") ||
            CUW4_FAILS(config.type < ChunkHeader::num_types, "invalid type") ||
            CUW4_FAILS(
                config.segment_size_log2 >= min_arena_segment_size_log2
                    && config.segment_size_log2 <= conf_max_chunk_size_log2,
                "invalid size of a segment"
            ) ||
            CUW4_FAILS(config.memory && is_aligned(config.memory, intpow2(config.segment_size_log2)), "invalid memory of segments") ||
            CUW4_FAILS(
                config.memory_size && is_aligned(config.memory_size, intpow2(config.segment_size_log2))
                    && config.memory_size <= intpow2(conf_max_chunk_size_log2),
                "invalid size of a chunk with segments"
            )
        ) {
            return {};
        }

        AllocShadowView shadow;
        if (config.shadow) {
            shadow = AllocShadowView::create({config.memory, config.memory_size}, config.shadow);
            if (!shadow) {
                return {};
            }
        }

        poison_memory(config.memory, config.memory_size);
        auto* segments = new (handle.ptr) ArenaSegments{};
        segments->chunk.header = ChunkHeader::create(config.owner, config.type);
        segments->memory = config.memory;
        segments->records = shadow.records;
        segments->segment_size = intpow2(config.segment_size_log2);
        segments->num_segments = (uint32)divpow2(config.memory_size, config.segment_size_log2);
        list_init(&segments->free);
        return {segments};
    }

    inline FastArena* ArenaSegmentsView::handle_(const void* ptr) const {
        auto* arena = (FastArena*)((uint64)ptr & -segments->segment_size);
        unpoison_memory(arena, sizeof(FastArena));
        return arena;
    }

    inline void* ArenaSegmentsView::segment_(uint32 index) const {
        return advance_ptr(segments->memory, (ptrdiff)(index * segments->segment_size));
    }

    // The memory of an arena is right behind its handle. Anything else in this place is not a handle.

    inline FastArena* ArenaSegmentsView::arena(const void* ptr) const {
        FastArena* arena = handle_(ptr);
        CUW4_CHECK(arena->range.memory == arena + 1, "invalid free: there is no arena at this address");
        return arena;
    }

    inline FastArena* ArenaSegmentsView::shared_arena(const void* ptr) const {
        FastArena* arena = handle_(ptr);
        CUW4_CHECK(arena->shared_range.memory == arena + 1, "invalid free: there is no arena at this address");
        return arena;
    }

    inline FastArena* ArenaSegmentsView::create_arena_(uint32 index) {
        FastArena* handle = handle_(segment_(index));
        void* memory = handle + 1;
        const uint64 offset = (uint64)subptr(memory, segments->memory);
        const uint64 size = segments->segment_size - sizeof(FastArena);
        FastArenaView arena = FastArenaView::create(Memory::from(handle), {
            .owner = header().owner(),
            .type = header().type(),
            .memory = memory,
            .memory_size = size,
            .shadow = segments->records
                ? Memory::from(segments->records + offset / conf_min_alignment, alloc_shadow_size(size))
                : Memory{},
        });
        CUW4_CHECK(arena, "cannot create an arena in a segment");
        return arena.arena;
    }

    inline FastArena* ArenaSegmentsView::acquire() {
        FastArena* arena = nullptr;
        if (ListEntry* entry = list_pop_head(&segments->free)) {
            arena = cuw4_field_to_obj(entry, FastArena, list_entry);
        } else if (segments->top < segments->num_segments) {
            arena = create_arena_(segments->top++);
        } else {
            return nullptr;
        }
        segments->num_used++;
        return arena;
    }

    inline void ArenaSegmentsView::release(FastArena* arena) {
        CUW4_ASSERT(segments->num_used, "the arena is already released");
        FastArenaView{arena}.reset();
        list_push_head(&segments->free, &arena->list_entry);
        segments->num_used--;
    }

    inline void ArenaSegmentsView::unpoison_handles() const {
        for (uint32 i = 0; i < segments->top; i++) {
            handle_(segment_(i));
        }
    }
}
