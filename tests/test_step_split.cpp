#include "cuw4/arena/step_split.hpp"

#include <vector>

#include "common/checks.hpp"

using namespace cuw4;

namespace {
    // the smallest size of every bin, straight from the definition
    std::vector<uint64> bin_bounds(uint64 max_size) {
        std::vector<uint64> bounds;
        auto add_step = [&](uint64 base, uint64 size) {
            for (uint64 split = 0; split < 8; split++) {
                bounds.push_back(base + split * size / 8);
            }
        };
        uint64 min_step = max_size >> 14;
        add_step(0, min_step);
        for (uint64 step = min_step; step < max_size; step *= 2) {
            add_step(step, step);
        }
        bounds.push_back(max_size);
        return bounds;
    }

    // Verifies sizes [first, last), the bins must be ascending, so the expected ones are found by the way.
    void check_sizes(uint64 max_size_log2, uint64 first, uint64 last, uint64 increment) {
        StepSplit step_split = StepSplit::create(max_size_log2);
        std::vector<uint64> bounds = bin_bounds(intpow2(max_size_log2));
        bounds.push_back(~uint64{});
        uint64 bin = 0;
        for (uint64 size = first; size < last; size += increment) {
            while (bounds[bin + 1] <= size) {
                bin++;
            }
            ASSERT_EQ(step_split.bin(size), bin) << size;
            if (size) {
                ASSERT_EQ(step_split.search_bin(size), bounds[bin] == size ? bin : bin + 1) << size;
            }
        }
    }
}

TEST(StepSplit, Bounds) {
    for (uint64 max_size_log2 = 21; max_size_log2 <= 30; max_size_log2++) {
        std::vector<uint64> bounds = bin_bounds(intpow2(max_size_log2));
        ASSERT_EQ(bounds.size(), StepSplit::num_bins);
        StepSplit step_split = StepSplit::create(max_size_log2);
        for (uint64 bin = 0; bin < bounds.size(); bin++) {
            EXPECT_EQ(step_split.bin(bounds[bin]), bin);
            if (bin) {
                EXPECT_EQ(step_split.bin(bounds[bin] - 1), bin - 1);
                EXPECT_EQ(step_split.search_bin(bounds[bin] - 1), bin);
                EXPECT_EQ(step_split.search_bin(bounds[bin]), bin);
                EXPECT_EQ(step_split.search_bin(bounds[bin] + 1), bin + 1);
            }
        }
    }
}

TEST(StepSplit, AllSizesOfTheSmallestMaximum) {
    check_sizes(21, 0, intpow2(21) + 1, 1);
}

// a remaining size is always a multiple of the minimum alignment
TEST(StepSplit, AllMultiplesOfMinAlignment) {
    check_sizes(26, 0, intpow2(26) + 1, conf_min_alignment);
}

// the zero step is the finest one, nothing depends on lower bits
TEST(StepSplit, AllSizesAroundSplitsOfTheBiggestMaximum) {
    constexpr uint64 split = intpow2(30 - 17);
    for (uint64 offset : {uint64{0}, uint64{1}, split / 2, split - 1}) {
        check_sizes(30, offset, intpow2(30) + 1, split);
    }
}

TEST(StepSplit, TooBigSizesAreNotFound) {
    for (uint64 max_size_log2 : {21, 26, 30}) {
        StepSplit step_split = StepSplit::create(max_size_log2);
        for (uint64 size : {intpow2(max_size_log2) + 1, intpow2(max_size_log2 + 1), uint64{1} << 48, ~uint64{}}) {
            EXPECT_EQ(step_split.search_bin(size), StepSplit::num_bins);
        }
    }
}

TEST(StepSplitDeathTest, Misuse) {
    EXPECT_ASSERT((void)StepSplit::create(20), "maximum size is too small");
    StepSplit step_split = StepSplit::create(21);
    EXPECT_ASSERT((void)step_split.search_bin(0), "size is zero");
    EXPECT_ASSERT((void)step_split.bin(intpow2(22)), "size is too big");
}
