#include "cuw4/arena/arena_list.hpp"

#include <deque>

#include "common/arenas.hpp"
#include "common/checks.hpp"

using namespace cuw4;

namespace {
    struct ArenaListTest : testing::Test {
        // new arena with something in use and the given remaining size
        FastArena* arena(uint64 remaining, uint32 group = 0) {
            ArenaChunk& chunk = chunks.emplace_back(&root, remaining + 32, false, group);
            EXPECT_TRUE(chunk.view().allocate(32, 32));
            return &chunk.arena;
        }

        static uint64 length(ListEntry* list) {
            uint64 length = 0;
            for (ListEntry* entry = list_head(list); entry; entry = list_next(list, entry)) {
                length++;
            }
            return length;
        }

        ArenaRoot root;
        std::deque<ArenaChunk> chunks;
        ArenaList list;
        ArenaListView view = ArenaListView::create(Memory::from(&list));
    };

    using ArenaListDeathTest = ArenaListTest;
}

TEST_F(ArenaListTest, Create) {
    ASSERT_TRUE(view);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(view.num_arenas(), 0u);
    EXPECT_EQ(view.acquire(32, 32), nullptr);

    EXPECT_FALSE(ArenaListView::create({}));
    EXPECT_FALSE(ArenaListView::create({&list, sizeof(list) - 1}));
    EXPECT_FALSE(ArenaListView::create({(char*)&list + 4, sizeof(list)}));
    EXPECT_FALSE(ArenaListView::create(Memory::from(&list), {.num_groups = 0}));
    EXPECT_FALSE(ArenaListView::create(Memory::from(&list), {.num_groups = conf_max_arena_groups + 1}));
}

TEST_F(ArenaListTest, CurrentIsReplacedByMuchBiggerOne) {
    FastArena* a = arena(1024);
    FastArena* b = arena(2048);
    FastArena* c = arena(2080);
    view.release(a);
    EXPECT_EQ(view.current(), a);
    view.release(b);
    EXPECT_EQ(view.current(), a);
    view.release(c);
    EXPECT_EQ(view.current(), c);
    EXPECT_EQ(view.num_arenas(), 3u);
    EXPECT_EQ(length(&list.spare[0]), 2u);
}

TEST_F(ArenaListTest, EmptyCurrentIsNotReplaced) {
    FastArena* small = arena(96);
    view.release(small);
    FastArenaView{small}.deallocate(FastArenaView{small}.memory(), 32);
    FastArenaView{small}.reset();
    view.release(arena(1024));
    EXPECT_EQ(view.current(), small);

    // neither it is considered to be exhausted
    EXPECT_NE(view.acquire(1024, 32), nullptr);
    EXPECT_EQ(view.acquire(1024, 32), nullptr);
    EXPECT_EQ(view.current(), small);
}

TEST_F(ArenaListTest, AcquireExtracts) {
    FastArena* a = arena(1024);
    FastArena* b = arena(1024);
    view.release(a);
    view.release(b);
    EXPECT_EQ(view.acquire(1024, 32), a);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(view.num_arenas(), 1u);
    EXPECT_EQ(view.acquire(1024, 32), b);
    EXPECT_EQ(b->list_entry.next, nullptr);
    EXPECT_EQ(view.num_arenas(), 0u);
}

TEST_F(ArenaListTest, ExhaustedIfRequestIsMoreThanTwiceTheRemainingSize) {
    view.release(arena(64));
    view.release(arena(128));
    ASSERT_EQ(length(&list.spare[0]), 1u);

    EXPECT_EQ(view.acquire(129, 32), nullptr);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(length(&list.spare[0]), 1u);
    EXPECT_EQ(length(&list.exhausted), 1u);

    EXPECT_EQ(view.acquire(256, 32), nullptr);
    EXPECT_EQ(length(&list.spare[0]), 1u);
    EXPECT_EQ(view.acquire(257, 32), nullptr);
    EXPECT_EQ(length(&list.spare[0]), 0u);
    EXPECT_EQ(length(&list.exhausted), 2u);
    EXPECT_EQ(view.num_arenas(), 2u);

    // never tried again
    EXPECT_EQ(view.acquire(32, 32), nullptr);
}

// padding does not make an arena exhausted
TEST_F(ArenaListTest, AlignmentIsRespected) {
    FastArena* a = arena(2048);
    view.release(a);
    EXPECT_EQ(view.acquire(32, 4096), nullptr);
    EXPECT_EQ(view.current(), a);
    EXPECT_EQ(view.acquire(1024, 1024), a);
}

// arenas that are tried in vain do not hide the others
TEST_F(ArenaListTest, EverySpareArenaGetsItsTurn) {
    FastArena* big = arena(96);
    view.release(arena(64));
    view.release(big);
    for (uint i = 0; i < 10; i++) {
        view.release(arena(64));
    }
    for (uint64 i = 0; i < 10 / conf_arena_list_probes; i++) {
        EXPECT_EQ(view.acquire(96, 32), nullptr);
    }
    EXPECT_EQ(view.acquire(96, 32), big);
    EXPECT_EQ(length(&list.spare[0]), 10u);
    EXPECT_EQ(length(&list.exhausted), 0u);
}

TEST_F(ArenaListTest, ExtractFromAnyPlace) {
    FastArena* current = arena(1024);
    FastArena* spare = arena(1024);
    FastArena* exhausted = arena(32);
    view.release(exhausted);
    EXPECT_EQ(view.acquire(65, 32), nullptr);
    view.release(current);
    view.release(spare);
    ASSERT_EQ(length(&list.exhausted), 1u);
    ASSERT_EQ(length(&list.spare[0]), 1u);

    uint64 num_arenas = 3;
    for (FastArena* arena : {exhausted, spare, current}) {
        view.extract(arena);
        EXPECT_EQ(view.num_arenas(), --num_arenas);
        EXPECT_EQ(arena->list_entry.next, nullptr);
    }
    EXPECT_EQ(view.acquire(32, 32), nullptr);
}

TEST_F(ArenaListTest, FullArenaIsExhausted) {
    FastArena* full = arena(0);
    view.release(full);
    EXPECT_EQ(view.acquire(32, 32), nullptr);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(length(&list.exhausted), 1u);
    view.extract(full);
    EXPECT_EQ(view.num_arenas(), 0u);
}

TEST_F(ArenaListTest, FirstGroupIsPreferred) {
    view = ArenaListView::create(Memory::from(&list), {.num_groups = conf_max_arena_groups});
    FastArena* current = arena(1024, 7);
    view.release(current);
    FastArena* arenas[] = {arena(512, 0), arena(1024, 0), arena(512, 3), arena(1024, 7)};
    for (FastArena* arena : {arenas[3], arenas[1], arenas[2], arenas[0]}) {
        view.release(arena);
    }
    EXPECT_EQ(length(&list.spare[0]), 2u);
    EXPECT_EQ(length(&list.spare[3]), 1u);
    EXPECT_EQ(length(&list.spare[7]), 1u);

    // the current one is still the first
    EXPECT_EQ(view.acquire(512, 32), current);
    for (FastArena* arena : arenas) {
        EXPECT_EQ(view.acquire(512, 32), arena);
    }
    EXPECT_EQ(view.acquire(512, 32), nullptr);
    EXPECT_EQ(view.num_arenas(), 0u);
}

// arenas of the first group that are tried in vain do not hide the other groups
TEST_F(ArenaListTest, EveryGroupIsTried) {
    view = ArenaListView::create(Memory::from(&list), {.num_groups = 2});
    view.release(arena(64));
    for (uint64 i = 0; i < 4 * conf_arena_list_probes; i++) {
        view.release(arena(64));
    }
    FastArena* big = arena(128, 1);
    view.release(big);
    EXPECT_EQ(view.acquire(128, 32), big);
    EXPECT_EQ(view.acquire(128, 32), nullptr);
}

TEST_F(ArenaListDeathTest, Misuse) {
    ArenaChunk empty{&root, 1024};
    EXPECT_ASSERT(view.release(&empty.arena), "nothing in the arena is in use");
    FastArena* a = arena(1024);
    EXPECT_ASSERT(view.extract(a), "the store is empty");
    view.release(a);
    FastArena* b = arena(1024);
    EXPECT_ASSERT(view.extract(b), "entry is not in a list");
    view.release(b);
    EXPECT_ASSERT(view.release(b), "entry is already in a list");
    EXPECT_ASSERT(view.release(arena(1024, 1)), "invalid group of an arena");
}
