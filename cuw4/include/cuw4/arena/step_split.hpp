#pragma once

// Step-split: maps sizes to a fixed number of bins, so that the width of a bin is proportional to the sizes in it.
//
// Sizes are divided into steps: the zero step and then a step per power of two. A step starts at its own size, except for
// the zero step. Every step is divided into 8 equal splits, a split is a bin. The last bin is for the maximum size only.
//
//     size  0      s      2s      4s              8s              max/2   max
//           | zero | s    | 2s    | 4s            |      ...      | max/2 |
//     bin   0      8      16      24              32              112     120
//                         |       |
//                         ||||||||| 8 splits of the size 2s / 8, bins 16..23
//
// 14 steps + the zero step give max = s * 2^14 and 15 * 8 + 1 = 121 bins for any maximum. The split of the zero step is max / 2^17,
// it must be at least a half of the minimum alignment, so max is at least 2 MiB. Remaining sizes of arenas are multiples of the minimum
// alignment, so for max = 2 MiB every second bin of the first two steps is always empty. For greater ones all bins are used.
//
// Let x be the size measured in splits of the zero step. The zero step and the step s have splits of the same size, so for them
// x is the bin. Every next step doubles the size of a split and starts 8 bins later. So for x with more than 4 significant bits:
//
//     x = 1abc?????, n dropped bits        bin = 8 * n + 1abc

#include "cuw4/base/assert.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/conf.hpp"

namespace cuw4 {
    struct StepSplit {
        static constexpr uint64 num_splits_log2 = 3;
        static constexpr uint64 num_steps = 14; // without the zero step
        static constexpr uint64 num_bins = mulpow2(num_steps + 1, num_splits_log2) + 1;

        static constexpr uint64 min_max_size_log2 = intlog2(conf_min_alignment) - 1 + num_splits_log2 + num_steps;

        // max_size_log2 must not be less than min_max_size_log2
        static constexpr StepSplit create(uint64 max_size_log2) {
            CUW4_ASSERT(max_size_log2 >= min_max_size_log2, "maximum size is too small");
            return {max_size_log2 - num_splits_log2 - num_steps};
        }

        // the bin that the size belongs to, the size must not be greater than the maximum
        constexpr uint64 bin(uint64 size) const {
            uint64 bin = bin_(size);
            CUW4_ASSERT(bin < num_bins, "size is too big");
            return bin;
        }

        // The first bin that has no sizes less than the given one. It is the next bin after the one of the previous size.
        // num_bins if the size is greater than the maximum. The size must not be zero, so the result is not zero either.
        constexpr uint64 search_bin(uint64 size) const {
            CUW4_ASSERT(size, "size is zero");
            uint64 bin = bin_(size - 1) + 1;
            return bin < num_bins ? bin : num_bins;
        }

        constexpr uint64 bin_(uint64 size) const {
            uint64 x = divpow2(size, zero_split_log2);
            uint64 step = intlog2(x | intpow2(num_splits_log2)) - num_splits_log2;
            return mulpow2(step, num_splits_log2) + divpow2(x, step);
        }

        uint64 zero_split_log2{};
    };

    static_assert(StepSplit::num_bins == 121 && StepSplit::min_max_size_log2 == 21);
}
