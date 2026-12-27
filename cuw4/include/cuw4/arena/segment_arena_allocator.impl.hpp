#pragma once

#include <new>
#include <utility>

#include "cuw4/arena/segment_arena_allocator.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/sanitizers.hpp"

namespace cuw4 {
    inline SegmentArenaAllocatorView SegmentArenaAllocatorView::create(Memory memory) {
        if (CUW4_FAILS(memory.fits<SegmentArenaAllocator>(), "invalid memory")) {
            return {};
        }
        auto* arenas = new (memory.ptr) SegmentArenaAllocator{};
        list_init(&arenas->chunks);
        return {arenas};
    }

    // always_inline: this is the hot path, as in ArenaAllocatorView
    [[gnu::always_inline]] inline void* SegmentArenaAllocatorView::allocate(uint64 size, uint64 alignment) {
        if (FastArena* arena = arenas->current) [[likely]] {
            if (void* ptr = FastArenaView{arena}.allocate(size, alignment)) [[likely]] {
                return ptr;
            }
        }
        return allocate_next_(arenas, size, alignment);
    }

    CUW4_RARE_CALL [[gnu::noinline]] inline void* SegmentArenaAllocatorView::allocate_next_(
        SegmentArenaAllocator* arenas, uint64 size, uint64 alignment
    ) {
        ListEntry* entry = list_head(&arenas->chunks);
        if (!entry) {
            return nullptr;
        }
        ArenaSegmentsView chunk{cuw4_field_to_obj(entry, ArenaSegments, list_entry)};
        FastArena* arena = chunk.acquire();
        CUW4_ASSERT(arena, "a chunk without free arenas is in the list");
        if (chunk.full()) {
            list_erase(entry);
        }
        CUW4_ASSERT(!arenas->current || !FastArenaView{arenas->current}.resettable(), "an empty arena is lost");
        arenas->current = arena;
        arenas->current_chunk = chunk.segments;
        void* ptr = FastArenaView{arena}.allocate(size, alignment);
        CUW4_CHECK(ptr, "request does not fit into an empty arena");
        return ptr;
    }

    inline void* SegmentArenaAllocatorView::allocate_from(ArenaSegments* chunk, uint64 size, uint64 alignment) {
        list_push_head(&arenas->chunks, &chunk->list_entry);
        return allocate_next_(arenas, size, alignment);
    }

    [[gnu::always_inline]] inline ArenaSegments* SegmentArenaAllocatorView::update_(ArenaSegments* chunk, FastArena* arena) {
        FastArenaView view{arena};
        if (!view.resettable()) [[likely]] {
            return nullptr;
        }
        if (arena == arenas->current) {
            view.reset();
            return nullptr;
        }
        return release_(arenas, chunk, arena);
    }

    [[gnu::always_inline]] inline ArenaSegments* SegmentArenaAllocatorView::deallocate(ArenaSegments* chunk, void* ptr, uint64 size) {
        FastArena* arena = ArenaSegmentsView{chunk}.arena(ptr);
        FastArenaView{arena}.deallocate(ptr, size);
        return update_(chunk, arena);
    }

    inline ArenaSegments* SegmentArenaAllocatorView::reclaim(ArenaSegments* chunk, FastArena* arena) {
        FastArenaView{arena}.reclaim();
        return update_(chunk, arena);
    }

    CUW4_RARE_CALL [[gnu::noinline]] inline ArenaSegments* SegmentArenaAllocatorView::release_(
        SegmentArenaAllocator* arenas, ArenaSegments* chunk, FastArena* arena
    ) {
        ArenaSegmentsView view{chunk};
        ListEntry* entry = &chunk->list_entry;
        if (!view.full()) {
            list_erase(entry);
        }
        view.release(arena);
        if (!view.empty()) {
            list_push_head(&arenas->chunks, entry);
            return nullptr;
        }
        if (arenas->idle && arenas->idle != chunk && ArenaSegmentsView{arenas->idle}.empty()) {
            return chunk;
        }
        arenas->idle = chunk;
        list_push_tail(&arenas->chunks, entry);
        return nullptr;
    }

    inline ArenaSegments* SegmentArenaAllocatorView::take_idle() {
        if (arenas->current && FastArenaView{arenas->current}.empty()) {
            FastArena* arena = std::exchange(arenas->current, nullptr);
            if (ArenaSegments* released = release_(arenas, std::exchange(arenas->current_chunk, nullptr), arena)) {
                return released;
            }
        }
        ArenaSegments* idle = std::exchange(arenas->idle, nullptr);
        if (!idle || !ArenaSegmentsView{idle}.empty()) {
            return nullptr;
        }
        list_erase(&idle->list_entry);
        return idle;
    }

    // An arena that is in use is found by a pointer or by the list of retired ones. The others are in these places.
    inline void SegmentArenaAllocatorView::unpoison_handles() {
        if (arenas->current) {
            unpoison_memory(arenas->current, sizeof(FastArena));
        }
        for (ListEntry* entry = list_head(&arenas->chunks); entry; entry = list_next(&arenas->chunks, entry)) {
            ArenaSegmentsView{cuw4_field_to_obj(entry, ArenaSegments, list_entry)}.unpoison_handles();
        }
    }
}
