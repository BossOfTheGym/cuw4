#include "cuw4/base/list_internal.hpp"

#include <algorithm>
#include <random>
#include <vector>

#include "common/checks.hpp"

using namespace cuw4;

namespace {
    using Entries = std::vector<ListEntry*>;

    // entries from head to tail, links are verified in both directions
    Entries content(ListEntry* list) {
        Entries entries;
        for (ListEntry* entry = list_head(list); entry; entry = list_next(list, entry)) {
            EXPECT_EQ(entry->prev->next, entry);
            EXPECT_EQ(entry->next->prev, entry);
            entries.push_back(entry);
        }
        return entries;
    }

    // the range is walked in both directions
    Entries content(ListRange range) {
        Entries entries;
        for (ListEntry* entry = range.head; entry; entry = list_range_next(range, entry)) {
            entries.push_back(entry);
        }
        Entries reversed;
        for (ListEntry* entry = range.tail; entry; entry = list_range_prev(range, entry)) {
            reversed.push_back(entry);
        }
        std::ranges::reverse(reversed);
        EXPECT_EQ(entries, reversed);
        return entries;
    }

    // before | range | after
    struct ListInternal : testing::Test {
        ListInternal() {
            list_init(&list);
            list_push_tail(&list, &before);
            list_push_tail(&list, &a);
            list_push_tail(&list, &after);
        }

        ListEntry list, before, after, a, b, c;
        ListRange range{&a, &a};
    };
}

TEST_F(ListInternal, OneEntry) {
    EXPECT_EQ(list_range_prev(range, &a), nullptr);
    EXPECT_EQ(list_range_next(range, &a), nullptr);
    range = list_range_erase(range, &a);
    EXPECT_TRUE(range.empty());
    EXPECT_EQ(range.tail, nullptr);
    EXPECT_EQ(content(&list), (Entries{&before, &after}));
}

TEST_F(ListInternal, AddBefore) {
    range = list_range_add_before(range, &a, &b);
    EXPECT_EQ(content(range), (Entries{&b, &a}));
    range = list_range_add_before(range, &a, &c);
    EXPECT_EQ(content(range), (Entries{&b, &c, &a}));
    EXPECT_EQ(content(&list), (Entries{&before, &b, &c, &a, &after}));
}

TEST_F(ListInternal, AddAfter) {
    range = list_range_add_after(range, &a, &b);
    EXPECT_EQ(content(range), (Entries{&a, &b}));
    range = list_range_add_after(range, &a, &c);
    EXPECT_EQ(content(range), (Entries{&a, &c, &b}));
    EXPECT_EQ(content(&list), (Entries{&before, &a, &c, &b, &after}));
}

TEST_F(ListInternal, EraseAnyPosition) {
    range = list_range_add_after(range, &a, &b);
    range = list_range_add_after(range, &b, &c);
    for (ListEntry* erased : {&a, &b, &c}) {
        Entries expected{&a, &b, &c};
        std::erase(expected, erased);
        ListRange rest = list_range_erase(range, erased);
        EXPECT_EQ(content(rest), expected);
        EXPECT_EQ(erased->next, nullptr);
        EXPECT_EQ(erased->prev, nullptr);
        expected.insert(expected.begin(), &before);
        expected.push_back(&after);
        EXPECT_EQ(content(&list), expected);

        if (erased == &a) {
            range = list_range_add_before(rest, &b, &a);
        } else {
            range = list_range_add_after(rest, erased == &b ? &a : &b, erased);
        }
        EXPECT_EQ(content(range), (Entries{&a, &b, &c}));
    }
}

// the range may be next to the terminator, on both sides
TEST_F(ListInternal, WholeList) {
    list_erase(&before);
    list_erase(&after);
    range = list_range_add_before(range, &a, &b);
    range = list_range_add_after(range, &a, &c);
    EXPECT_EQ(content(range), (Entries{&b, &a, &c}));
    EXPECT_EQ(content(&list), content(range));
    for (ListEntry* entry : {&a, &c, &b}) {
        range = list_range_erase(range, entry);
        EXPECT_EQ(content(&list), content(range));
    }
    EXPECT_TRUE(list_empty(&list));
    EXPECT_TRUE(range.empty());
}

// A list that consists of ranges, as the lists of segments do. A new range is put to either end of the list.
TEST(ListInternalModel, RandomOperations) {
    constexpr uint num_ranges = 5;
    constexpr uint num_entries = 40;
    std::minstd_rand random{42};
    ListEntry list, entries[num_entries];
    list_init(&list);
    ListRange ranges[num_ranges];
    Entries models[num_ranges];
    std::vector<uint> order; // of ranges in the list
    uint num_created = 0;
    uint num_splits = 0; // additions in the middle
    for (uint i = 0; i < 20000; i++) {
        ListEntry* entry = &entries[random() % num_entries];
        uint owner = 0;
        while (owner < num_ranges && std::ranges::find(models[owner], entry) == models[owner].end()) {
            owner++;
        }
        if (owner < num_ranges) {
            ranges[owner] = list_range_erase(ranges[owner], entry);
            std::erase(models[owner], entry);
            if (models[owner].empty()) {
                std::erase(order, owner);
            }
        } else if (i / 1000 % 2 == 0 || random() % 4 == 0) { // from time to time almost everything is erased
            owner = random() % num_ranges;
            Entries& model = models[owner];
            if (model.empty()) {
                const bool head = random() % 2;
                (head ? list_push_head : list_push_tail)(&list, entry);
                order.insert(head ? order.begin() : order.end(), owner);
                ranges[owner] = {entry, entry};
                model.push_back(entry);
                num_created++;
            } else {
                const uint64 index = random() % model.size();
                const bool after = random() % 2;
                ranges[owner] = (after ? list_range_add_after : list_range_add_before)(ranges[owner], model[index], entry);
                model.insert(model.begin() + index + after, entry);
                num_splits += index + after > 0 && index + after + 1 < model.size();
            }
        }

        Entries expected;
        for (uint range : order) {
            expected.insert(expected.end(), models[range].begin(), models[range].end());
        }
        ASSERT_EQ(content(&list), expected);
        for (uint range = 0; range < num_ranges; range++) {
            ASSERT_EQ(content(ranges[range]), models[range]);
            ASSERT_EQ(ranges[range].empty(), models[range].empty());
        }
    }
    EXPECT_GT(num_created, 100u);
    EXPECT_GT(num_splits, 100u);
}

TEST(ListInternalDeathTest, Misuse) {
    ListEntry list, a, b;
    list_init(&list);
    EXPECT_ASSERT((void)list_range_add_before({}, &a, &b), "an empty range has no place in the list");
    EXPECT_ASSERT((void)list_range_add_after({}, &a, &b), "an empty range has no place in the list");
    list_push_head(&list, &a);
    EXPECT_ASSERT((void)list_range_add_before({&a, &a}, &a, &a), "entry is already in a list");
    EXPECT_ASSERT((void)list_range_erase({&b, &b}, &b), "entry is not in a list");
}
