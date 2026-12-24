#pragma once

// Intrusive circular doubly linked list.
// The list itself is a terminator entry that points to the first and to the last entry, an empty list points to itself.
// Because of that a list must not be moved. An entry that is not in a list is zeroed.

#include "cuw4/base/assert.hpp"

namespace cuw4 {
    struct ListEntry {
        ListEntry* prev{};
        ListEntry* next{};
    };

    inline void list_init(ListEntry* list) {
        list->prev = list;
        list->next = list;
    }

    inline bool list_empty(const ListEntry* list) {
        return list->next == list;
    }

    // nullptr if the list is empty
    inline ListEntry* list_head(ListEntry* list) {
        return list_empty(list) ? nullptr : list->next;
    }

    // the entry after the given one, nullptr if it is the last one
    inline ListEntry* list_next(ListEntry* list, ListEntry* entry) {
        return entry->next == list ? nullptr : entry->next;
    }

    inline void list_push_head(ListEntry* list, ListEntry* entry) {
        CUW4_ASSERT(!entry->next && !entry->prev, "entry is already in a list");
        entry->prev = list;
        entry->next = list->next;
        list->next->prev = entry;
        list->next = entry;
    }

    // the terminator is an entry too: the tail is right before it
    inline void list_push_tail(ListEntry* list, ListEntry* entry) {
        list_push_head(list->prev, entry);
    }

    inline void list_erase(ListEntry* entry) {
        CUW4_ASSERT(entry->next && entry->prev, "entry is not in a list");
        entry->prev->next = entry->next;
        entry->next->prev = entry->prev;
        *entry = {};
    }

    // nullptr if the list is empty
    inline ListEntry* list_pop_head(ListEntry* list) {
        ListEntry* entry = list_head(list);
        if (entry) {
            list_erase(entry);
        }
        return entry;
    }
}
