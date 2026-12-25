#include "cuw4/arena/arena_list.hpp"

#include <deque>

#include "common/arenas.hpp"
#include "common/checks.hpp"

using namespace cuw4;

namespace {
    struct ArenaListTest : testing::Test {
        // new arena with something in use and the given remaining size
        FastArena* arena(uint64 remaining, uint64 num_records = 0) {
            ArenaChunk& chunk = chunks.emplace_back(&root, remaining + 16, num_records);
            EXPECT_TRUE(chunk.view().allocate(16));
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
    EXPECT_EQ(view.acquire(16), nullptr);

    EXPECT_FALSE(ArenaListView::create({}));
    EXPECT_FALSE(ArenaListView::create({&list, sizeof(list) - 1}));
    EXPECT_FALSE(ArenaListView::create({(char*)&list + 4, sizeof(list)}));
}

TEST_F(ArenaListTest, CurrentIsReplacedByMuchBiggerOne) {
    FastArena* a = arena(1024);
    FastArena* b = arena(2048);
    FastArena* c = arena(2064);
    view.release(a);
    EXPECT_EQ(view.current(), a);
    view.release(b);
    EXPECT_EQ(view.current(), a);
    view.release(c);
    EXPECT_EQ(view.current(), c);
    EXPECT_EQ(view.num_arenas(), 3u);
    EXPECT_EQ(length(&list.spare), 2u);
}

TEST_F(ArenaListTest, EmptyCurrentIsNotReplaced) {
    FastArena* small = arena(48);
    view.release(small);
    FastArenaView{small}.deallocate(FastArenaView{small}.memory(), 16);
    FastArenaView{small}.reset();
    view.release(arena(1024));
    EXPECT_EQ(view.current(), small);

    // neither it is considered to be exhausted
    EXPECT_NE(view.acquire(1024), nullptr);
    EXPECT_EQ(view.acquire(1024), nullptr);
    EXPECT_EQ(view.current(), small);
}

TEST_F(ArenaListTest, AcquireExtracts) {
    FastArena* a = arena(1024);
    FastArena* b = arena(1024);
    view.release(a);
    view.release(b);
    EXPECT_EQ(view.acquire(1024), a);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(view.num_arenas(), 1u);
    EXPECT_EQ(view.acquire(1024), b);
    EXPECT_EQ(b->list_entry.next, nullptr);
    EXPECT_EQ(view.num_arenas(), 0u);
}

TEST_F(ArenaListTest, ExhaustedIfRequestIsMoreThanTwiceTheRemainingSize) {
    view.release(arena(64));
    view.release(arena(128));
    ASSERT_EQ(length(&list.spare), 1u);

    EXPECT_EQ(view.acquire(129), nullptr);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(length(&list.spare), 1u);
    EXPECT_EQ(length(&list.exhausted), 1u);

    EXPECT_EQ(view.acquire(256), nullptr);
    EXPECT_EQ(length(&list.spare), 1u);
    EXPECT_EQ(view.acquire(257), nullptr);
    EXPECT_EQ(length(&list.spare), 0u);
    EXPECT_EQ(length(&list.exhausted), 2u);
    EXPECT_EQ(view.num_arenas(), 2u);

    // never tried again
    EXPECT_EQ(view.acquire(16), nullptr);
}

// the remaining size is a multiple of the alignment, so a size that fits still fits after it is rounded up
TEST_F(ArenaListTest, AlignedArenas) {
    ArenaChunk chunk{&root, 4096, 0, 1024};
    ASSERT_EQ(chunk.view().allocate(16), chunk.memory);
    view.release(&chunk.arena);
    EXPECT_EQ(view.acquire(3073), nullptr);
    EXPECT_EQ(view.current(), &chunk.arena);
    EXPECT_EQ(view.acquire(3072), &chunk.arena);
    EXPECT_EQ(chunk.view().allocate(2049), advance_ptr(chunk.memory, 1024));
    EXPECT_EQ(chunk.view().remaining(), 0u);
}

// arenas that are tried in vain do not hide the others
TEST_F(ArenaListTest, EverySpareArenaGetsItsTurn) {
    FastArena* big = arena(96);
    view.release(arena(64));
    view.release(big);
    for (uint i = 0; i < 10; i++) {
        view.release(arena(64));
    }
    EXPECT_EQ(view.acquire(96), nullptr);
    EXPECT_EQ(view.acquire(96), nullptr);
    EXPECT_EQ(view.acquire(96), big);
    EXPECT_EQ(length(&list.spare), 10u);
    EXPECT_EQ(length(&list.exhausted), 0u);
}

TEST_F(ArenaListTest, ExtractFromAnyPlace) {
    FastArena* current = arena(1024);
    FastArena* spare = arena(1024);
    FastArena* exhausted = arena(16);
    view.release(exhausted);
    EXPECT_EQ(view.acquire(64), nullptr);
    view.release(current);
    view.release(spare);
    ASSERT_EQ(length(&list.exhausted), 1u);
    ASSERT_EQ(length(&list.spare), 1u);

    uint64 num_arenas = 3;
    for (FastArena* arena : {exhausted, spare, current}) {
        view.extract(arena);
        EXPECT_EQ(view.num_arenas(), --num_arenas);
        EXPECT_EQ(arena->list_entry.next, nullptr);
    }
    EXPECT_EQ(view.acquire(16), nullptr);
}

TEST_F(ArenaListTest, SealedArenaIsExhausted) {
    FastArena* sealed = arena(1024, 1);
    ASSERT_EQ(FastArenaView{sealed}.remaining(), 0u);
    view.release(sealed);
    EXPECT_EQ(view.acquire(16), nullptr);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(length(&list.exhausted), 1u);
    view.extract(sealed);
    EXPECT_EQ(view.num_arenas(), 0u);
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
}
