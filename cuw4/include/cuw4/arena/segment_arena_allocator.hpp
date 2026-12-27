#pragma once

// Segment arena allocator: allocates from small arenas, segments of the chunks of the rca. See core/arena_segments.hpp for the structure
// below it. Whoever uses it creates chunks with segments, finds the chunk a pointer belongs to and releases the chunks that are returned.
//
//     current --- the request does not fit ---> full --- everything is freed ---> free ---> current
//        ^ |
//        +-+ everything is freed: reset in place
//
// * All allocations are made from the current arena. When a request does not fit the arena is left for good: nobody looks for space in it, it
//   waits until everything in it is freed. It is in no list, a free finds it by the address and its counter tells when it is empty.
// * The next arena is a free one, otherwise a segment that was never used. If there are none, a new chunk is needed. The current arena
//   stays until it is replaced.
// * A chunk is in the list while it has free arenas. The chunk that got one back last goes first: its memory is the most likely to be in the
//   cache of the cpu.
// * One chunk without used arenas is kept, at the end of the list. So a thread that allocates and frees at the border between two chunks does
//   not take and return them all the time. All others are returned at once. take_idle gives up the last one too.
//
// Threads: everything is called by the owner thread. Other threads use FastArenaView::retire, see fast_arena.hpp. The arena itself goes to
// the list of its owner, chunks are not involved.
//
// The list contains a terminator, so the allocator must not be moved.

#include "cuw4/base/list.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/core/arena_segments.hpp"
#include "cuw4/core/fast_arena.hpp"

namespace cuw4 {
    struct SegmentArenaAllocator {
        FastArena* current{};
        ArenaSegments* current_chunk{}; // the one the current arena belongs to
        ArenaSegments* idle{};          // The last chunk that became empty, may be nullptr. It may be in use again. No other one is empty.
        ListEntry chunks{};
    };

    struct SegmentArenaAllocatorView {
        static SegmentArenaAllocatorView create(Memory memory);

        // The size must not be zero, see max_full_size_of_segment for the limit. nullptr if a new chunk is needed.
        [[nodiscard]] void* allocate(uint64 size, uint64 alignment);

        // The chunk is new, it becomes a part of the allocator.
        [[nodiscard]] void* allocate_from(ArenaSegments* chunk, uint64 size, uint64 alignment);

        // The chunk must be a part of the allocator. Returns it if it is not needed anymore, otherwise nullptr.
        [[nodiscard]] ArenaSegments* deallocate(ArenaSegments* chunk, void* ptr, uint64 size);

        // Same for the memory retired by other threads. The arena belongs to the chunk and is popped from RetiredChunks.
        [[nodiscard]] ArenaSegments* reclaim(ArenaSegments* chunk, FastArena* arena);

        // Gives up the current arena if it is empty and the chunk that is kept. Returns a chunk that is not needed anymore, has to be repeated
        // until there is none.
        [[nodiscard]] ArenaSegments* take_idle();

        // asan: must be called when the allocator passes from one process to another, see arena_segments.hpp
        void unpoison_handles();

        explicit operator bool() const {
            return arenas;
        }

        // Static for the same reason as ArenaAllocatorView::allocate_slow_.
        // replaces the current arena and allocates from the new one, nullptr if there is none
        CUW4_RARE_CALL static void* allocate_next_(SegmentArenaAllocator* arenas, uint64 size, uint64 alignment);
        // The arena is empty and is not the current one. Returns the chunk if it is not needed anymore.
        CUW4_RARE_CALL static ArenaSegments* release_(SegmentArenaAllocator* arenas, ArenaSegments* chunk, FastArena* arena);

        // something in the arena was freed
        ArenaSegments* update_(ArenaSegments* chunk, FastArena* arena);

        SegmentArenaAllocator* arenas{};
    };
}

#include "cuw4/arena/segment_arena_allocator.impl.hpp"
