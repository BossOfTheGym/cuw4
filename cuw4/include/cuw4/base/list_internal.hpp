#pragma once

// Operations on a range inside of an intrusive list, see list.hpp:
//
//     list <-> a <-> [ head <-> b <-> tail ] <-> c <-> list
//
// * The head and the tail describe the range completely, nothing is stored in the entries. Neither the entries around the range nor the list are
//   needed, so a list may consist of many ranges.
// * Operations that change the range return the new one, the old one must not be used anymore.
// * An empty range has no place in the list. The first entry is put there by the functions of list.hpp, {entry, entry} is its range.

#include "cuw4/base/assert.hpp"
#include "cuw4/base/list.hpp"

namespace cuw4 {
    struct ListRange {
        bool empty() const {
            return !head;
        }

        ListEntry* head{}; // both are nullptr if the range is empty
        ListEntry* tail{};
    };

    // the position is an entry of the range
    [[nodiscard]] inline ListRange list_range_add_before(ListRange range, ListEntry* position, ListEntry* entry) {
        CUW4_ASSERT(!range.empty(), "an empty range has no place in the list");
        list_push_tail(position, entry); // any entry can be taken for the terminator
        return {position == range.head ? entry : range.head, range.tail};
    }

    // the position is an entry of the range
    [[nodiscard]] inline ListRange list_range_add_after(ListRange range, ListEntry* position, ListEntry* entry) {
        CUW4_ASSERT(!range.empty(), "an empty range has no place in the list");
        list_push_head(position, entry);
        return {range.head, position == range.tail ? entry : range.tail};
    }

    // nullptr if the entry is the first one of the range
    inline ListEntry* list_range_prev(ListRange range, ListEntry* entry) {
        return entry == range.head ? nullptr : entry->prev;
    }

    // nullptr if the entry is the last one of the range
    inline ListEntry* list_range_next(ListRange range, ListEntry* entry) {
        return entry == range.tail ? nullptr : entry->next;
    }

    // The entry must be in the range. The range becomes empty after the last one.
    [[nodiscard]] inline ListRange list_range_erase(ListRange range, ListEntry* entry) {
        ListEntry* prev = list_range_prev(range, entry);
        ListEntry* next = list_range_next(range, entry);
        list_erase(entry);
        return {prev ? range.head : next, next ? range.tail : prev};
    }
}
