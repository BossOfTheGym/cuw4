#include "cuw4/arena/step_split_bins.hpp"

#include <deque>
#include <utility>

#include "common/arenas.hpp"
#include "common/checks.hpp"

using namespace cuw4;

namespace {
    // The maximum is 2 MiB, so a split of the zero step is 16 bytes and the sizes [256, 512) are divided into bins of 32 bytes.
    struct StepSplitBinsTest : testing::Test {
        // new arena with something in use and the given remaining size
        FastArena* arena(uint64 remaining, uint64 num_records = 0) {
            ArenaChunk& chunk = chunks.emplace_back(&root, remaining + 16, num_records);
            EXPECT_TRUE(chunk.view().allocate(16));
            return &chunk.arena;
        }

        // the current arena that cannot serve anything, so only the bins are left
        void release_exhausted_current() {
            view.release(arena(0));
        }

        // Puts an arena into the bins.
        FastArena* put(uint64 remaining) {
            FastArena* current = bins.current;
            bins.current = &blocker.arena;
            FastArena* added = arena(remaining);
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
    EXPECT_EQ(view.acquire(16), nullptr);

    StepSplitBins other;
    auto create = [&](Memory memory, uint64 max_arena_size_log2) {
        return !!StepSplitBinsView::create(memory, {max_arena_size_log2});
    };
    EXPECT_TRUE(create(Memory::from(&other), 30));
    EXPECT_FALSE(create(Memory::from(&other), 20));
    EXPECT_FALSE(create(Memory::from(&other), 31));
    EXPECT_FALSE(create({}, 21));
    EXPECT_FALSE(create({&other, sizeof(other) - 1}, 21));
    EXPECT_FALSE(create({(char*)&other + 4, sizeof(other)}, 21));
}

TEST_F(StepSplitBinsTest, CurrentIsTriedFirst) {
    FastArena* current = arena(4096);
    view.release(current);
    put(256);
    EXPECT_EQ(view.acquire(256), current);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(view.num_arenas(), 1u);
}

TEST_F(StepSplitBinsTest, CurrentIsReplacedByMuchBiggerOne) {
    FastArena* a = arena(1024);
    FastArena* b = arena(2048);
    FastArena* c = arena(2064);
    for (FastArena* arena : {a, b, c}) {
        view.release(arena);
    }
    EXPECT_EQ(view.current(), c);
    EXPECT_EQ(view.num_arenas(), 3u);
    EXPECT_EQ(view.acquire(2064), c);
    EXPECT_EQ(view.acquire(2048), b);
    EXPECT_EQ(view.acquire(1024), a);
    EXPECT_EQ(view.acquire(16), nullptr);
}

TEST_F(StepSplitBinsTest, SmallestSuitableBin) {
    release_exhausted_current();
    FastArena* big = put(1 << 20);
    FastArena* a = put(256);
    FastArena* b = put(288);
    EXPECT_EQ(view.acquire(100), a);
    EXPECT_EQ(view.acquire(257), b);
    EXPECT_EQ(view.acquire(16), big);
    EXPECT_EQ(view.acquire(16), nullptr);
    EXPECT_EQ(view.num_arenas(), 1u);
}

// 272 and 256 are in the same bin, so the arena is big enough but is not found
TEST_F(StepSplitBinsTest, BinOfTheRequestIsSkipped) {
    release_exhausted_current();
    FastArena* a = put(272);
    EXPECT_EQ(view.acquire(272), nullptr);
    EXPECT_EQ(view.acquire(257), nullptr);
    EXPECT_EQ(view.acquire(256), a);
}

// the remaining size is a multiple of the alignment, so a size that fits still fits after it is rounded up
TEST_F(StepSplitBinsTest, AlignedArenas) {
    release_exhausted_current();
    ArenaChunk chunk{&root, 4096, 0, 1024};
    ASSERT_EQ(chunk.view().allocate(16), chunk.memory);
    FastArena* current = std::exchange(bins.current, &blocker.arena);
    view.release(&chunk.arena);
    bins.current = current;
    EXPECT_EQ(view.acquire(3073), nullptr);
    EXPECT_EQ(view.acquire(3072), &chunk.arena);
    EXPECT_EQ(chunk.view().allocate(2049), advance_ptr(chunk.memory, 1024));
    EXPECT_EQ(chunk.view().remaining(), 0u);
}

TEST_F(StepSplitBinsTest, TooBigRequests) {
    view.release(arena((1 << 21) - 16));
    put((1 << 21) - 16);
    EXPECT_EQ(view.acquire(1 << 21), nullptr);
    EXPECT_EQ(view.acquire(uint64{1} << 48), nullptr);
    EXPECT_EQ(view.acquire(~uint64{}), nullptr);
    EXPECT_EQ(view.num_arenas(), 2u);
}

TEST_F(StepSplitBinsTest, ExtractFromAnyPlace) {
    FastArena* current = arena(1 << 20);
    view.release(current);
    FastArena* arenas[] = {put(256), put(272), put(1024), put(0)};
    uint64 num_arenas = 5;
    for (FastArena* arena : arenas) {
        view.extract(arena);
        EXPECT_EQ(view.num_arenas(), --num_arenas);
        EXPECT_EQ(arena->list_entry.next, nullptr);
        // the bit is reset together with the last arena of the bin
        EXPECT_EQ(bins.present.get(bins.step_split.bin(256)), arena == arenas[0]);
    }
    EXPECT_EQ(bins.present.get_first_set(), StepSplit::num_bins);
    view.extract(current);
    EXPECT_EQ(view.current(), nullptr);
    EXPECT_EQ(view.num_arenas(), 0u);
}

TEST_F(StepSplitBinsTest, SealedArenaIsExhausted) {
    release_exhausted_current();
    FastArena* sealed = arena(1024, 1);
    ASSERT_EQ(FastArenaView{sealed}.remaining(), 0u);
    view.release(sealed);
    EXPECT_TRUE(bins.present.get(0));
    EXPECT_EQ(view.acquire(16), nullptr);
    view.extract(sealed);
    EXPECT_FALSE(bins.present.get(0));
}

TEST_F(StepSplitBinsDeathTest, Misuse) {
    ArenaChunk empty{&root, 1024};
    EXPECT_ASSERT(view.release(&empty.arena), "nothing in the arena is in use");
    FastArena* a = arena(1024);
    EXPECT_ASSERT(view.extract(a), "the store is empty");
    view.release(a);
    EXPECT_ASSERT(view.extract(arena(1024)), "entry is not in a list");
    view.release(arena(1 << 22)); // becomes current, so it is not noticed
    EXPECT_ASSERT(view.release(arena(1 << 22)), "size is too big");
}
