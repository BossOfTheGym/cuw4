#include "cuw4/base/list.hpp"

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
}

TEST(List, Empty) {
    ListEntry list;
    list_init(&list);
    EXPECT_TRUE(list_empty(&list));
    EXPECT_EQ(list_head(&list), nullptr);
    EXPECT_EQ(list_pop_head(&list), nullptr);
    EXPECT_TRUE(list_empty(&list));
}

TEST(List, PushPop) {
    ListEntry list, a, b, c;
    list_init(&list);
    list_push_head(&list, &a);
    EXPECT_FALSE(list_empty(&list));
    list_push_head(&list, &b);
    list_push_head(&list, &c);
    EXPECT_EQ(content(&list), (Entries{&c, &b, &a}));

    EXPECT_EQ(list_pop_head(&list), &c);
    EXPECT_EQ(list_pop_head(&list), &b);
    EXPECT_EQ(list_pop_head(&list), &a);
    EXPECT_TRUE(list_empty(&list));
}

TEST(List, PushTail) {
    ListEntry list, a, b, c;
    list_init(&list);
    list_push_tail(&list, &a);
    list_push_tail(&list, &b);
    list_push_head(&list, &c);
    EXPECT_EQ(content(&list), (Entries{&c, &a, &b}));
}

TEST(List, EraseAnyPosition) {
    for (uint erased = 0; erased < 3; erased++) {
        ListEntry list, entries[3];
        list_init(&list);
        Entries expected;
        for (ListEntry& entry : entries) {
            list_push_head(&list, &entry);
            expected.insert(expected.begin(), &entry);
        }
        list_erase(&entries[erased]);
        std::erase(expected, &entries[erased]);
        EXPECT_EQ(content(&list), expected);

        list_push_head(&list, &entries[erased]);
        expected.insert(expected.begin(), &entries[erased]);
        EXPECT_EQ(content(&list), expected);
    }
}

TEST(List, RandomOperations) {
    std::minstd_rand random{42};
    ListEntry list, entries[16];
    list_init(&list);
    Entries model;
    for (uint i = 0; i < 10000; i++) {
        ListEntry* entry = &entries[random() % 16];
        if (auto found = std::ranges::find(model, entry); found != model.end()) {
            list_erase(entry);
            model.erase(found);
        } else {
            list_push_head(&list, entry);
            model.insert(model.begin(), entry);
        }
        ASSERT_EQ(content(&list), model);
    }
}

TEST(ListDeathTest, Misuse) {
    ListEntry list, entry;
    list_init(&list);
    EXPECT_ASSERT(list_erase(&entry), "entry is not in a list");
    list_push_head(&list, &entry);
    EXPECT_ASSERT(list_push_head(&list, &entry), "entry is already in a list");
}
