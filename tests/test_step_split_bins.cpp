#include "cuw4/arena/step_split_bins.hpp"

#include <algorithm>
#include <cstring>
#include <deque>

#include "common/arenas.hpp"
#include "common/checks.hpp"

using namespace cuw4;

namespace {
    // The maximum is 2 MiB, so sizes [256, 512) are divided into bins of 32 bytes and [512, 1024) into bins of 64 bytes.
    struct StepSplitBinsTest : testing::Test {
        // new arena with something in use and the given remaining size
        FastArena* arena(uint64 remaining, uint32 group = 0) {
            ArenaChunk& chunk = chunks.emplace_back(&root, remaining + 32, false, group);
            EXPECT_TRUE(chunk.view().allocate(32, 32));
            return &chunk.arena;
        }

        // the current arena that cannot serve anything, so only the bins are left
        void release_exhausted_current() {
            view.release(arena(0));
        }

        // Puts an arena into the bins.
        FastArena* put(uint64 remaining, uint32 group = 0) {
            FastArena* current = bins.current;
            bins.current = &blocker.arena;
            FastArena* added = arena(remaining, group);
            view.release(added);
            EXPECT_EQ(bins.current, &blocker.arena);
            bins.current = current;
            return added;
        }

        ArenaRoot root;
        std::deque<ArenaChunk> chunks;
        ArenaChunk blocker{&root, 1 << 21}; // empty, so it is never replaced
        StepSplitBins bins;
        StepSplitBinsView view = StepSplitBinsView::create(Memory::from(&bins), {.max_arena_size_log2 = 21});
    };

    using StepSplitBinsDeathTest = StepSplitBinsTest;
}

TEST_F(StepSplitBinsTest, Create) {
    ASSERT_TRUE(view);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(view.num_arenas(), 0u);
    EXPECT_EQ(view.acquire(32, 32), nullptr);

    StepSplitBins other;
    auto create = [&](Memory memory, uint64 max_arena_size_log2, uint64 num_groups = 1) {
        return !!StepSplitBinsView::create(memory, {max_arena_size_log2, num_groups});
    };
    EXPECT_TRUE(create(Memory::from(&other), 30));
    EXPECT_FALSE(create(Memory::from(&other), 20));
    EXPECT_FALSE(create(Memory::from(&other), 31));
    EXPECT_TRUE(create(Memory::from(&other), 21, conf_max_arena_groups));
    EXPECT_FALSE(create(Memory::from(&other), 21, 0));
    EXPECT_FALSE(create(Memory::from(&other), 21, conf_max_arena_groups + 1));
    EXPECT_FALSE(create({}, 21));
    EXPECT_FALSE(create({&other, sizeof(other) - 1}, 21));
    EXPECT_FALSE(create({(char*)&other + 4, sizeof(other)}, 21));
}

TEST_F(StepSplitBinsTest, CurrentIsTriedFirst) {
    FastArena* current = arena(4096);
    view.release(current);
    put(256);
    EXPECT_EQ(view.acquire(256, 32), current);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(view.num_arenas(), 1u);
}

TEST_F(StepSplitBinsTest, CurrentIsReplacedByMuchBiggerOne) {
    FastArena* a = arena(1024);
    FastArena* b = arena(2048);
    FastArena* c = arena(2080);
    for (FastArena* arena : {a, b, c}) {
        view.release(arena);
    }
    EXPECT_EQ(view.current(), c);
    EXPECT_EQ(view.num_arenas(), 3u);
    EXPECT_EQ(view.acquire(2080, 32), c);
    EXPECT_EQ(view.acquire(2048, 32), b);
    EXPECT_EQ(view.acquire(1024, 32), a);
    EXPECT_EQ(view.acquire(32, 32), nullptr);
}

TEST_F(StepSplitBinsTest, SmallestSuitableBin) {
    release_exhausted_current();
    FastArena* big = put(1 << 20);
    FastArena* a = put(256);
    FastArena* b = put(288);
    EXPECT_EQ(view.acquire(100, 32), a);
    EXPECT_EQ(view.acquire(257, 32), b);
    EXPECT_EQ(view.acquire(32, 32), big);
    EXPECT_EQ(view.acquire(32, 32), nullptr);
    EXPECT_EQ(view.num_arenas(), 1u);
}

// 544 and 512 are in the same bin, so the arena is big enough but is not found
TEST_F(StepSplitBinsTest, BinOfTheRequestIsSkipped) {
    release_exhausted_current();
    FastArena* a = put(544);
    EXPECT_EQ(view.acquire(544, 32), nullptr);
    EXPECT_EQ(view.acquire(513, 32), nullptr);
    EXPECT_EQ(view.acquire(512, 32), a);
}

TEST_F(StepSplitBinsTest, WorstPaddingIsAssumed) {
    release_exhausted_current();
    FastArena* a = put(320);
    EXPECT_EQ(view.acquire(256, 128), nullptr);
    EXPECT_EQ(view.acquire(225, 128), nullptr);
    EXPECT_EQ(view.acquire(224, 128), a);
    EXPECT_TRUE(FastArenaView{a}.can_allocate(224, 128));

    // alignment less than the minimum changes nothing
    FastArena* b = put(256);
    EXPECT_EQ(view.acquire(256, 1), b);
}

// a better fit in a later group does not matter
TEST_F(StepSplitBinsTest, FirstGroupIsPreferred) {
    view = StepSplitBinsView::create(Memory::from(&bins), {.max_arena_size_log2 = 21, .num_groups = conf_max_arena_groups});
    FastArena* current = arena(4096, 7);
    view.release(current);
    FastArena* last = put(256, 7);
    FastArena* middle = put(512, 3);
    FastArena* first_big = put(1 << 20, 0);
    FastArena* first_small = put(128, 0);

    EXPECT_EQ(view.acquire(256, 32), current);
    EXPECT_EQ(view.acquire(256, 32), first_big);
    EXPECT_EQ(view.acquire(256, 32), middle);
    EXPECT_EQ(view.acquire(256, 32), last);
    EXPECT_EQ(view.acquire(256, 32), nullptr);
    EXPECT_EQ(view.acquire(128, 32), first_small);
    EXPECT_EQ(view.num_arenas(), 0u);
}

// The tla relies on it: its pages are not touched in vain.
TEST_F(StepSplitBinsTest, UnusedGroupsAreNotTouched) {
    std::memset((void*)&bins, 0xAB, sizeof(bins));
    ASSERT_TRUE(StepSplitBinsView::create(Memory::from(&bins), {.max_arena_size_log2 = 21, .num_groups = 2}));
    auto untouched = [](const auto& field) {
        auto* bytes = (const unsigned char*)&field;
        return std::all_of(bytes, bytes + sizeof(field), [](unsigned char byte) { return byte == 0xAB; });
    };
    for (uint64 group = 0; group < conf_max_arena_groups; group++) {
        EXPECT_EQ(untouched(bins.bins[group]), group >= 2);
        EXPECT_EQ(untouched(bins.present[group]), group >= 2);
    }
}

TEST_F(StepSplitBinsTest, TooBigRequests) {
    view.release(arena((1 << 21) - 32));
    put((1 << 21) - 32);
    EXPECT_EQ(view.acquire(1 << 21, 32), nullptr);
    EXPECT_EQ(view.acquire(1 << 21, 4096), nullptr);
    EXPECT_EQ(view.acquire(uint64{1} << 48, 32), nullptr);
    EXPECT_EQ(view.num_arenas(), 2u);
}

TEST_F(StepSplitBinsTest, ExtractFromAnyPlace) {
    FastArena* current = arena(1 << 20);
    view.release(current);
    FastArena* arenas[] = {put(512), put(544), put(1024), put(0)};
    uint64 num_arenas = 5;
    for (FastArena* arena : arenas) {
        view.extract(arena);
        EXPECT_EQ(view.num_arenas(), --num_arenas);
        EXPECT_EQ(arena->list_entry.next, nullptr);
        // the bit is reset together with the last arena of the bin
        EXPECT_EQ(bins.present[0].get(bins.step_split.bin(512)), arena == arenas[0]);
    }
    EXPECT_EQ(bins.present[0].get_first_set(), StepSplit::num_bins);
    view.extract(current);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(view.num_arenas(), 0u);
}

TEST_F(StepSplitBinsTest, FullArenaIsExhausted) {
    release_exhausted_current();
    FastArena* full = arena(0);
    view.release(full);
    EXPECT_TRUE(bins.present[0].get(0));
    EXPECT_EQ(view.acquire(32, 32), nullptr);
    view.extract(full);
    EXPECT_FALSE(bins.present[0].get(0));
}

TEST_F(StepSplitBinsDeathTest, Misuse) {
    ArenaChunk empty{&root, 1024};
    EXPECT_ASSERT(view.release(&empty.arena), "nothing in the arena is in use");
    FastArena* a = arena(1024);
    EXPECT_ASSERT(view.extract(a), "the store is empty");
    view.release(a);
    EXPECT_ASSERT(view.extract(arena(1024)), "entry is not in a list");
    EXPECT_ASSERT(view.release(arena(1024, 1)), "invalid group of an arena");
    EXPECT_ASSERT((void)view.acquire(~uint64{}, 4096), "size is too big");
    view.release(arena(1 << 22)); // becomes current, so it is not noticed
    EXPECT_ASSERT(view.release(arena(1 << 22)), "size is too big");
}
