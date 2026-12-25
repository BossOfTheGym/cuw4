#pragma once

// Contract of arena stores. A store keeps arenas of one arena allocator and decides which of them serves a request.
//
// * Every arena is in exactly one place: it is either the current one or in one of the lists.
// * Allocations are made from the current arena while it can serve them. Only the current arena may be allocated from without
//   extracting it: lists are arranged by the remaining size. Frees do not change it, so they are allowed anywhere.
// * An arena that is reset must be the current one or extracted. So only the current arena may be empty, and an empty arena
//   that nobody frees to anymore is never lost in a list.
//
// Groups: a store may be divided into groups, FastArena::group tells which one an arena belongs to. If the current arena cannot serve a
// request the groups are tried in ascending order, a better fit in a later group does not matter. So arenas of the last groups starve,
// become empty and are returned sooner. What the groups mean is up to the user of the store.
//
// Threads: everything is called by the owner thread. Stores use only the volatile cacheline of an arena, so other threads
// may retire memory of the stored arenas meanwhile.
//
// Stores contain list terminators, so they must not be moved.

#include <concepts>
#include <utility>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/list.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/core/fast_arena.hpp"

namespace cuw4 {
    template<class View>
    concept ArenaStoreView = requires(View view, const View& const_view, FastArena* arena, uint64 size, uint64 alignment) {
        // Extracts an arena that can serve the request. nullptr if none is found, a store does not have to try all arenas.
        // The size must not be zero, size + alignment must not overflow.
        { view.acquire(size, alignment) } -> std::same_as<FastArena*>;
        // Puts an extracted or a new arena into the store. Something in the arena must be in use.
        { view.release(arena) } -> std::same_as<void>;
        // removes an arena that is in the store
        { view.extract(arena) } -> std::same_as<void>;
        // the arena to try first, may be nullptr
        { const_view.current() } -> std::same_as<FastArena*>;
        { const_view.num_arenas() } -> std::same_as<uint64>;
    };

    // nullptr is allowed and gives nullptr
    inline FastArena* entry_to_arena(ListEntry* entry) {
        return cuw4_field_to_obj(entry, FastArena, list_entry);
    }

    // Makes the arena current if there is none or if the present one has much less space left. An empty arena is never replaced.
    // Returns the arena that has to be put into a list, nullptr if there is none.
    [[nodiscard]] inline FastArena* offer_current(FastArena*& current, FastArena* arena) {
        CUW4_ASSERT(!FastArenaView{arena}.resettable(), "nothing in the arena is in use");
        if (!current) {
            current = arena;
            return nullptr;
        }
        FastArenaView view{current};
        if (!view.empty() && FastArenaView{arena}.remaining() > 2 * view.remaining()) {
            return std::exchange(current, arena);
        }
        return arena;
    }
}
