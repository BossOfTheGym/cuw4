#pragma once

// Arena store for allocations that are small compared to an arena. See arena_store.hpp for the contract.
//
// Almost any arena can serve almost any small request, so there is no need to sort arenas:
// * spare      arenas that may be useful, a list per group. At most conf_arena_list_probes arenas of a group are tried per request.
//              An arena that is tried in vain goes to the tail, so every arena gets its turn;
// * exhausted  arenas that are never tried again. An arena gets here if a request is more than twice its remaining size,
//              so at most a half of such a request is wasted per arena.
//
// The store knows nothing about the limits of size and alignment. If they are at most the size of the smallest arena then
// an empty arena serves any request.

#include "cuw4/arena/arena_store.hpp"
#include "cuw4/base/conf.hpp"
#include "cuw4/base/list.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/core/fast_arena.hpp"

namespace cuw4 {
    struct ArenaList {
        FastArena* current{};
        uint64 num_arenas{};
        uint64 num_groups{};
        ListEntry spare[conf_max_arena_groups]{};
        ListEntry exhausted{};
    };

    struct ArenaListConfig {
        uint64 num_groups{1}; // up to conf_max_arena_groups
    };

    struct ArenaListView {
        // Falsy view if the config is invalid.
        static ArenaListView create(Memory memory, const ArenaListConfig& config = {});

        [[nodiscard]] FastArena* acquire(uint64 size, uint64 alignment);
        void release(FastArena* arena);
        void extract(FastArena* arena);

        FastArena* current() const {
            return list->current;
        }

        uint64 num_arenas() const {
            return list->num_arenas;
        }

        explicit operator bool() const {
            return list;
        }

        FastArena* acquire_spare_(ListEntry* spare, uint64 size, uint64 alignment);

        ArenaList* list{};
    };

    static_assert(ArenaStoreView<ArenaListView>);
}

#include "cuw4/arena/arena_list.impl.hpp"
