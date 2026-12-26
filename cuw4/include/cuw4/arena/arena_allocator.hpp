#pragma once

// Arena allocator: allocates from arenas kept in a store, see arena_store.hpp. It is only a view, all data is in the store.
// Whoever uses it creates arenas, knows which arena a pointer belongs to and releases arenas that are returned to it.
//
// * Limits of size and alignment are up to the user. The size must not be zero, the alignment is any power of two.
// * The size passed to deallocate is the one that was passed to allocate.
// * An arena is reset as soon as nothing in it is in use. The current one stays in place, so an allocator that is used by turns
//   for allocations and frees does not lose its arena. Any other arena is extracted and returned.
//
// Threads: everything is called by the owner thread. Other threads use FastArenaView::retire, see fast_arena.hpp.

#include "cuw4/arena/arena_store.hpp"
#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/fast_arena.hpp"

namespace cuw4 {
    template<ArenaStoreView StoreView>
    struct ArenaAllocatorView {
        // nullptr if a new arena is needed
        [[nodiscard]] void* allocate(uint64 size, uint64 alignment);

        // The arena is new or has just been returned by this allocator, it becomes a part of the store.
        // It must be able to serve the request (critical check).
        [[nodiscard]] void* allocate_from(FastArena* arena, uint64 size, uint64 alignment);

        // The arena must be in the store. Returns it if it is not needed anymore, otherwise nullptr.
        [[nodiscard]] FastArena* deallocate(FastArena* arena, void* ptr, uint64 size);

        // same for the memory retired by other threads, the arena must be popped from RetiredChunks
        [[nodiscard]] FastArena* reclaim(FastArena* arena);

        // Extracts the current arena if it is empty, otherwise returns nullptr. No other arena may be empty.
        [[nodiscard]] FastArena* take_idle();

        // Static: a view whose address is taken would have to live in memory, that is a cost for the hot path.
        static void* allocate_slow_(StoreView store, uint64 size, uint64 alignment);
        FastArena* reset_(FastArena* arena);

        StoreView store{};
    };
}

#include "cuw4/arena/arena_allocator.impl.hpp"
