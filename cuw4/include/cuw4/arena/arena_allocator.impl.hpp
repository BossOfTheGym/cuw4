#pragma once

#include "cuw4/arena/arena_allocator.hpp"
#include "cuw4/base/assert.hpp"

namespace cuw4 {
    // always_inline: gcc makes a call here, the view and everything around it is then passed through memory
    template<ArenaStoreView StoreView>
    [[gnu::always_inline]] inline void* ArenaAllocatorView<StoreView>::allocate(uint64 size) {
        if (FastArena* arena = store.current()) [[likely]] {
            if (void* ptr = FastArenaView{arena}.allocate(size)) [[likely]] {
                return ptr;
            }
        }
        return allocate_slow_(store, size);
    }

    template<ArenaStoreView StoreView>
    [[gnu::noinline]] void* ArenaAllocatorView<StoreView>::allocate_slow_(StoreView store, uint64 size) {
        FastArena* arena = store.acquire(size);
        return arena ? ArenaAllocatorView{store}.allocate_from(arena, size) : nullptr;
    }

    template<ArenaStoreView StoreView>
    void* ArenaAllocatorView<StoreView>::allocate_from(FastArena* arena, uint64 size) {
        void* ptr = FastArenaView{arena}.allocate(size);
        CUW4_CHECK(ptr, "arena cannot serve the request it was chosen for");
        store.release(arena);
        return ptr;
    }

    template<ArenaStoreView StoreView>
    FastArena* ArenaAllocatorView<StoreView>::deallocate(FastArena* arena, void* ptr, uint64 size) {
        FastArenaView view{arena};
        view.deallocate(ptr, size);
        return view.resettable() ? reset_(arena) : nullptr;
    }

    template<ArenaStoreView StoreView>
    FastArena* ArenaAllocatorView<StoreView>::reclaim(FastArena* arena) {
        FastArenaView view{arena};
        view.reclaim();
        return view.resettable() ? reset_(arena) : nullptr;
    }

    template<ArenaStoreView StoreView>
    FastArena* ArenaAllocatorView<StoreView>::reset_(FastArena* arena) {
        bool current = arena == store.current();
        if (!current) {
            store.extract(arena); // before the reset, it changes the remaining size
        }
        FastArenaView{arena}.reset();
        return current ? nullptr : arena;
    }

    template<ArenaStoreView StoreView>
    FastArena* ArenaAllocatorView<StoreView>::take_idle() {
        FastArena* arena = store.current();
        if (!arena || !FastArenaView{arena}.empty()) {
            return nullptr;
        }
        store.extract(arena);
        return arena;
    }
}
