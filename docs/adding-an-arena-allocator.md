# How to add an arena allocator

An arena allocator is an arena store, a policy that selects an arena, plus `ArenaAllocatorView`, which is the same for
all stores. So to add an allocator means to write a store and connect it to the tla. The terms are explained in
[architecture](architecture.md#terms).

This guide adds an allocator for tiny allocations, up to 64 bytes. Its store looks through all arenas and takes the
first one that has enough space. All code is complete.

## 1. Write the store

Read the contract in [arena_store.hpp](../cuw4/include/cuw4/arena/arena_store.hpp) first. A store has a current arena,
the one that is tried first, and keeps the other ones as it likes. It provides five functions:

| function | meaning |
| --- | --- |
| `acquire(size, alignment)` | take an arena that can serve the request out of the store, or return `nullptr` |
| `release(arena)` | put an arena into the store |
| `extract(arena)` | take this arena out of the store |
| `current()` | the current arena or `nullptr` |
| `num_arenas()` | number of arenas in the store |

The function `offer_current` decides in `release` which arena is the current one. Use it: it never replaces an empty
arena, this is a part of the contract. The list entry for the store is in the arena itself, `FastArena::list_entry`, so
a store allocates nothing.

`cuw4/include/cuw4/arena/first_fit_arenas.hpp`:

```cpp
#pragma once

// Arena store that looks through all its arenas and takes the first suitable one. See arena_store.hpp for the contract.
// It wastes little memory, but the time of a search grows with the number of arenas.

#include "cuw4/arena/arena_store.hpp"
#include "cuw4/base/list.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/core/fast_arena.hpp"

namespace cuw4 {
    struct FirstFitArenas {
        FastArena* current{};
        uint64 num_arenas{};
        ListEntry others{};
    };

    struct FirstFitArenasView {
        static FirstFitArenasView create(Memory memory);

        [[nodiscard]] FastArena* acquire(uint64 size, uint64 alignment);
        void release(FastArena* arena);
        void extract(FastArena* arena);

        FastArena* current() const {
            return arenas->current;
        }

        uint64 num_arenas() const {
            return arenas->num_arenas;
        }

        explicit operator bool() const {
            return arenas;
        }

        FirstFitArenas* arenas{};
    };

    static_assert(ArenaStoreView<FirstFitArenasView>);
}

#include "cuw4/arena/first_fit_arenas.impl.hpp"
```

`cuw4/include/cuw4/arena/first_fit_arenas.impl.hpp`:

```cpp
#pragma once

#include <new>

#include "cuw4/arena/first_fit_arenas.hpp"
#include "cuw4/base/assert.hpp"

namespace cuw4 {
    inline FirstFitArenasView FirstFitArenasView::create(Memory memory) {
        if (CUW4_FAILS(memory.fits<FirstFitArenas>(), "invalid memory")) {
            return {};
        }
        auto* arenas = new (memory.ptr) FirstFitArenas{};
        list_init(&arenas->others);
        return {arenas};
    }

    inline FastArena* FirstFitArenasView::acquire(uint64 size, uint64 alignment) {
        FastArena* arena = arenas->current;
        if (!arena || !FastArenaView{arena}.can_allocate(size, alignment)) {
            arena = entry_to_arena(list_head(&arenas->others));
            while (arena && !FastArenaView{arena}.can_allocate(size, alignment)) {
                arena = entry_to_arena(list_next(&arenas->others, &arena->list_entry));
            }
        }
        if (arena) {
            extract(arena);
        }
        return arena;
    }

    inline void FirstFitArenasView::release(FastArena* arena) {
        if (FastArena* other = offer_current(arenas->current, arena)) {
            list_push_head(&arenas->others, &other->list_entry);
        }
        arenas->num_arenas++;
    }

    inline void FirstFitArenasView::extract(FastArena* arena) {
        CUW4_ASSERT(arenas->num_arenas, "the store is empty");
        if (arena == arenas->current) {
            arenas->current = nullptr;
        } else {
            list_erase(&arena->list_entry);
        }
        arenas->num_arenas--;
    }
}
```

CMake finds new headers and tests itself.

## 2. Test the store

[tests/test_arena_allocator.cpp](../tests/test_arena_allocator.cpp) has tests that work with any store. Include the new
header there and describe the store next to `ListTraits`:

```cpp
    struct FirstFitTraits {
        using Store = FirstFitArenas;
        using View = FirstFitArenasView;

        static constexpr uint64 max_arena_size = 1 << 21;
        static constexpr uint64 max_size = 1 << 14;

        static View create(Store* store) {
            return View::create(Memory::from(store));
        }

        // everything except the current arena
        static std::vector<FastArena*> listed(Store& store) {
            std::vector<FastArena*> arenas;
            append_list(arenas, &store.others);
            return arenas;
        }

        // verifies that a request was not rejected in vain
        static void check_rejected(Store& store, uint64 size, uint64 alignment) {
            for (FastArena* arena : listed(store)) {
                EXPECT_FALSE(FastArenaView{arena}.can_allocate(size, alignment));
            }
        }
    };
```

Add it to the list of tested stores:

```cpp
    using Stores = testing::Types<ListTraits, FirstFitTraits, BinsTraits<21>, BinsTraits<30>>;
```

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target test_arena_allocator
build/tests/test_arena_allocator
```

The random test requires that a store reuses arenas that are not the current one. A store that never does it is valid,
but does not pass this check.

At this point the store can be used in any allocator built from the core. The next steps add it to the allocator of
cuw4. All files are in [cuw4/include/cuw4/alloc](../cuw4/include/cuw4/alloc).

## 3. Add a kind of arenas

The header of a chunk stores a type, which tells what arena allocator the arena belongs to. The type is a pair: category
and kind. In `arena_category.hpp` add a kind and replace the number of kinds, which is written there as `2`:

```cpp
    // which arena allocator of the category
    enum class ArenaKind : uint32 { Small, Large, Tiny };

    inline constexpr uint32 num_arena_kinds = 3;

    // Type of an arena stored in its header, tells which arena allocator the arena belongs to.
    struct ArenaType {
        static constexpr ArenaType from_raw(uint32 raw) {
            return {(ArenaCategory)(raw / num_arena_kinds), (ArenaKind)(raw % num_arena_kinds)};
        }

        constexpr uint32 raw() const {
            return (uint32)category * num_arena_kinds + (uint32)kind;
        }

        ArenaCategory category{};
        ArenaKind kind{};
    };

    static_assert(num_arena_categories * num_arena_kinds <= ChunkHeader::num_types);
```

## 4. Put the store into the tla

`thread_local_allocator.hpp`, include `cuw4/arena/first_fit_arenas.hpp` and add a field:

```cpp
    struct ArenaSet {
        ArenaList small{};
        StepSplitBins large{};
        FirstFitArenas tiny{};
    };
```

`thread_local_allocator.impl.hpp`, `ThreadLocalAllocatorView::create`. A tla starts as zeroed memory, so a store must be
created even if it looks like it has nothing to initialize:

```cpp
            if (!ArenaListView::create(Memory::from(&set.small))
                || !FirstFitArenasView::create(Memory::from(&set.tiny))
                || !StepSplitBinsView::create(Memory::from(&set.large), {.max_arena_size_log2 = config.max_chunk_size_log2[i]})) {
                return {};
            }
```

## 5. Use it

Three places in `tla_view.impl.hpp`.

`with_arenas_` finds the arena allocator by the type. Allocation, free and reclaim go through it:

```cpp
        ArenaSet& set = tla->arenas[(uint32)type.category];
        switch (type.kind) {
            case ArenaKind::Small: return function(ArenaAllocatorView<ArenaListView>{{&set.small}});
            case ArenaKind::Large: return function(ArenaAllocatorView<StepSplitBinsView>{{&set.large}});
            case ArenaKind::Tiny: return function(ArenaAllocatorView<FirstFitArenasView>{{&set.tiny}});
        }
        CUW4_ABORT("invalid type of an arena");
```

`allocate` selects the kind for a request:

```cpp
        bool small = size <= limits.size_cutoff && alignment <= limits.size_cutoff;
        constexpr uint64 tiny_cutoff = 64;
        bool tiny = size <= tiny_cutoff && alignment <= tiny_cutoff;
        ArenaType type{category, tiny ? ArenaKind::Tiny : small ? ArenaKind::Small : ArenaKind::Large};
```

`release_idle` goes through all types. **The compiler does not notice if this one is forgotten**, the last chunk of the
new allocator would never be released:

```cpp
        for (uint32 raw_type = 0; raw_type < num_arena_categories * num_arena_kinds; raw_type++) {
```

Nothing else changes: free, retire, reclaim, death of threads and fork work with any arena.

## 6. Test the allocator

Run all tests. Two of them fail because they check what was changed on purpose:

- `ArenaType.RawValues` in `tests/test_allocator.cpp`: replace `2` by `num_arena_kinds`, and the expected value by that
  of the last type, `ArenaKind::Tiny` and `11u`.
- `TlaView.Stats` in `tests/test_tla_view.cpp`: allocations of 100 bytes and of 1 byte do not share a chunk anymore, so
  2 chunks are expected instead of 1.

Add a check of the selection to `TlaView.CutoffSelectsArenas`:

```cpp
    EXPECT_EQ(arena_type(test.view, user.allocate(64, 64)).kind, ArenaKind::Tiny);
    EXPECT_EQ(arena_type(test.view, user.allocate(65, 16)).kind, ArenaKind::Small);
    EXPECT_EQ(arena_type(test.view, user.allocate(16, 128)).kind, ArenaKind::Small);
```

Then run the configurations with sanitizers too: `scripts/test_matrix.sh`.

## Things to keep in mind

- A new kind costs memory: a thread that uses it has at least one more chunk per category. It also adds a branch to
  every allocation.
- An empty chunk must be able to serve any request that is sent to the arena allocator. The size of a chunk is selected
  by the size of the request, and the beginning of a chunk satisfies any supported alignment, so this holds by itself.
- If a limit such as `tiny_cutoff` should be configurable, add a field to `alloc/options.hpp`, a line to `visit_options`
  and a check of the value in `alloc/options.impl.hpp`, and the key to `cuw4.conf`. A test verifies that `cuw4.conf`
  lists every key with its default value.
- `TlaMemoryView` works only with `FastArena`. Another kind of chunk handle needs more changes, see [contract of the
  core](core-contract.md#what-the-allocator-adds).

## Adding a category

To keep some allocations apart from the others a new category is enough, no store is needed. The steps for a category
`Messages`:

1. `alloc/arena_category.hpp`: add `Messages` to the end of `ArenaCategory` and increment `num_arena_categories`.
2. `cuw4.hpp`: add `CUW4_CATEGORY_MESSAGES` before `CUW4_NUM_CATEGORIES` and declare `cuw4_alloc_messages`. This changes
   the size of the structs with statistics, so programs must be compiled again.
3. `src/cuw4.cpp`: define the function in the same way as `cuw4_alloc_long_term`.
4. `src/stats.cpp`: add a `static_assert` for the new value next to the others.
5. `tests/test_api.cpp`: add the function to `alloc_functions`.
