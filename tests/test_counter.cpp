#include "cuw4/atomic/counter.hpp"

#include <gtest/gtest.h>

#include "common/threads.hpp"

using namespace cuw4;

namespace {
    struct Stats {
        struct Region {
            bool operator==(const Region&) const = default;

            uint64 used{};
            uint64 total{};
        };

        bool operator==(const Stats&) const = default;

        uint64 allocated{};
        Region regions[3]{};
        uint64 freed{};
    };
}

TEST(Counter, SingleWriter) {
    uint64 counter = 10;
    counter_add(counter, 5);
    EXPECT_EQ(counter, 15u);
    counter_sub(counter, 14);
    EXPECT_EQ(counter, 1u);
    counter_add(counter, 1ull << 40);
    EXPECT_EQ(counter, (1ull << 40) + 1);
}

TEST(Counter, Shared) {
    uint64 counter = 10;
    shared_counter_add(counter, 1ull << 40);
    EXPECT_EQ(counter, (1ull << 40) + 10);
    shared_counter_sub(counter, 1ull << 40);
    EXPECT_EQ(counter, 10u);
}

TEST(Counter, CopyTakesEveryField) {
    const Stats stats{1, {{2, 3}, {4, 5}, {6, 7}}, 8};
    EXPECT_EQ(copy_counters(stats), stats);
}

TEST(Counter, ResetClearsEveryField) {
    Stats stats{1, {{2, 3}, {4, 5}, {6, 7}}, 8};
    reset_counters(stats);
    EXPECT_EQ(stats, Stats{});
}

TEST(Counter, SharedUpdatesAreNotLost) {
    constexpr uint num_threads = 8;
    constexpr uint64 num_ops = 100000;
    uint64 counter = 0;
    run_threads(num_threads, [&](uint thread) {
        for (uint64 i = 0; i < num_ops; i++) {
            shared_counter_add(counter, thread + 2);
            shared_counter_sub(counter, 1);
        }
    });
    EXPECT_EQ(counter, num_ops * num_threads * (num_threads + 1) / 2);
}

// a copy taken while the counters are changed contains only values that existed
TEST(Counter, CopyWhileUpdated) {
    constexpr uint64 step = (1ull << 32) + 1;
    constexpr uint64 num_steps = 200000;
    Stats stats;
    run_threads(3, [&](uint thread) {
        if (thread == 0) {
            for (uint64 i = 0; i < num_steps; i++) {
                counter_add(stats.allocated, step);
                shared_counter_add(stats.regions[1].used, step);
                counter_add(stats.freed, step);
            }
            return;
        }
        Stats previous;
        while (previous.freed != num_steps * step) {
            Stats copy = copy_counters(stats);
            for (auto field : {&Stats::allocated, &Stats::freed}) {
                ASSERT_EQ(copy.*field % step, 0u);
                ASSERT_GE(copy.*field, previous.*field);
            }
            ASSERT_EQ(copy.regions[1].used % step, 0u);
            ASSERT_GE(copy.regions[1].used, previous.regions[1].used);
            previous = copy;
        }
    });
    EXPECT_EQ(copy_counters(stats), stats);
}
