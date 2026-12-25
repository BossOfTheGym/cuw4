#pragma once

#include <new>

#include "cuw4/arena/arena_list.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/conf.hpp"

namespace cuw4 {
    inline ArenaListView ArenaListView::create(Memory memory, const ArenaListConfig& config) {
        if (CUW4_FAILS(memory.fits<ArenaList>(), "invalid memory") ||
            CUW4_FAILS(config.num_groups && config.num_groups <= conf_max_arena_groups, "invalid number of groups")
        ) {
            return {};
        }
        auto* list = new (memory.ptr) ArenaList{};
        list->num_groups = config.num_groups;
        for (ListEntry& spare : list->spare) {
            list_init(&spare);
        }
        list_init(&list->exhausted);
        return {list};
    }

    // is it not worth trying the arena again after it has failed to serve the request
    inline bool arena_exhausted_(FastArenaView arena, uint64 size) {
        return size > 2 * arena.remaining();
    }

    inline FastArena* ArenaListView::acquire(uint64 size, uint64 alignment) {
        if (FastArena* arena = list->current) {
            FastArenaView view{arena};
            if (view.can_allocate(size, alignment)) {
                extract(arena);
                return arena;
            }
            if (!view.empty() && arena_exhausted_(view, size)) {
                list->current = nullptr;
                list_push_head(&list->exhausted, &arena->list_entry);
            }
        }

        for (uint64 group = 0; group < list->num_groups; group++) {
            if (FastArena* arena = acquire_spare_(&list->spare[group], size, alignment)) {
                return arena;
            }
        }
        return nullptr;
    }

    inline FastArena* ArenaListView::acquire_spare_(ListEntry* spare, uint64 size, uint64 alignment) {
        ListEntry* last = spare->prev; // do not try an arena twice
        for (uint64 i = 0; i < conf_arena_list_probes && !list_empty(spare); i++) {
            FastArena* arena = entry_to_arena(list_pop_head(spare));
            FastArenaView view{arena};
            if (view.can_allocate(size, alignment)) {
                list->num_arenas--;
                return arena;
            }
            if (arena_exhausted_(view, size)) {
                list_push_head(&list->exhausted, &arena->list_entry);
            } else {
                list_push_tail(spare, &arena->list_entry);
            }
            if (&arena->list_entry == last) {
                break;
            }
        }
        return nullptr;
    }

    inline void ArenaListView::release(FastArena* arena) {
        CUW4_ASSERT(arena->group < list->num_groups, "invalid group of an arena");
        if (FastArena* spare = offer_current(list->current, arena)) {
            list_push_head(&list->spare[spare->group], &spare->list_entry);
        }
        list->num_arenas++;
    }

    inline void ArenaListView::extract(FastArena* arena) {
        CUW4_ASSERT(list->num_arenas, "the store is empty");
        if (arena == list->current) {
            list->current = nullptr;
        } else {
            list_erase(&arena->list_entry);
        }
        list->num_arenas--;
    }
}
