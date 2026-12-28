#pragma once

// Sizes of chunks that pools give out, up to one limit. There are two lists of them:
//
//     powers of two     1 << shift        32, 64, 128, ...
//     half-steps        3 << shift        96, 192, 384, ...       each is 3/4 of a power of two
//
// The shift is at least 5 in both, so a chunk is aligned to 1 << shift if it lies at a multiple of its size from an aligned address.
// There is no size 48: its alignment would be less than the minimum.

#include <array>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/conf.hpp"

namespace cuw4 {
    // What a request takes: the size rounded up to the alignment, at least the minimum. Zero for size zero, alignment zero and everything
    // that does not fit into 64 bits, so `full - 1 < limit` rejects them together with sizes that are too big.
    // The last byte of the result is the last byte of the size with all bits below the alignment set.
    constexpr uint64 full_size(uint64 size, uint64 alignment) {
        return ((size - 1) | (alignment - 1) | (conf_min_alignment - 1)) + 1;
    }

    struct PoolSize {
        static constexpr uint32 min_shift = 5;
        static constexpr uint32 max_shift = 20;                        // of a power of two, half-steps are below it
        static constexpr uint32 num_powers = max_shift - min_shift + 1;
        static constexpr uint32 num_halves = num_powers - 2;
        static constexpr uint32 num_sizes = num_powers + num_halves;

        static constexpr PoolSize power(uint32 shift) {
            return {(uint8)(shift - min_shift)};
        }

        static constexpr PoolSize half_step(uint32 shift) {
            return {(uint8)(num_powers + shift - min_shift)};
        }

        // The smallest size for a request, `full` is its full_size, not greater than the greatest size.
        //
        // The alignment needs no check. A half-step 3 << s is taken only if 2 << s < full <= 3 << s. full is a multiple of the alignment, and this
        // range has no multiples of 2 << s or more, so the alignment is at most 1 << s, the same as of the half-step. A power of two is a
        // multiple of any alignment that is not greater than itself.
        static constexpr PoolSize at_least(uint64 full) {
            CUW4_ASSERT(full && is_aligned(full, conf_min_alignment) && full <= uint64{1} << max_shift, "invalid full size");
            const uint32 s = (uint32)intlog2(full - 1) - 1; // 2 << s < full <= 4 << s
            return full <= uint64{3} << s ? half_step(s) : power(s + 2);
        }

        constexpr bool operator==(const PoolSize&) const = default;

        constexpr explicit operator bool() const {
            return index < num_sizes;
        }

        constexpr bool half() const {
            return index >= num_powers;
        }

        constexpr uint32 shift() const {
            return min_shift + index % num_powers;
        }

        constexpr uint64 size() const {
            return sizes_[index];
        }

        constexpr uint64 alignment() const {
            return uint64{1} << shift();
        }

        // Only for bytes in the statistics, the choice does not need it. Every operation counts them, and computing the size is 1 - 5 % slower.
        static constexpr std::array<uint32, num_sizes> sizes_ = [] {
            std::array<uint32, num_sizes> sizes{};
            for (uint32 i = 0; i < num_sizes; i++) {
                sizes[i] = i < num_powers ? uint32{1} << (min_shift + i) : uint32{3} << (min_shift + i - num_powers);
            }
            return sizes;
        }();

        uint8 index{num_sizes}; // powers of two first, then half-steps. num_sizes means no size
    };

    static_assert(sizeof(PoolSize) == 1);
    static_assert(conf_min_alloc_size == 1 << PoolSize::min_shift && conf_min_alignment == 1 << PoolSize::min_shift);

    // Sizes that share segments of one size, and so chunks of the rca. A segment of the first two groups has at most 512 chunks.
    struct PoolGroup {
#ifndef CUW4_EXP_TINY
#define CUW4_EXP_TINY 14
#endif
#ifndef CUW4_EXP_SMALL
#define CUW4_EXP_SMALL 16
#endif
        static constexpr uint32 num_groups = 3;
        static constexpr uint32 max_segments_log2 = 7; // of a chunk of the rca, see SegmentPool

#ifndef CUW4_EXP_MIN
#define CUW4_EXP_MIN 8
#endif
#ifndef CUW4_EXP_MAX
#define CUW4_EXP_MAX 4096
#endif
        // May a segment of another group be used, by the number of chunks in it. It is better than one more chunk of the rca.
        static constexpr bool shares(uint32 num_chunks) {
            return num_chunks >= CUW4_EXP_MIN && num_chunks <= CUW4_EXP_MAX;
        }

        // the best group for the size
        static constexpr uint32 of(PoolSize size) {
            return (size.size() > 96) + (size.size() > 768);
        }
    };

    // Describes all segment pools of an allocator.
    struct PoolConfig {
        constexpr bool enabled() const {
            return max_size_log2;
        }

        // the greatest size, zero if there are none
        constexpr uint64 max_size() const {
            return max_size_log2 ? intpow2(max_size_log2) : 0;
        }

        constexpr bool has(PoolSize size) const {
            return size.size() <= max_size();
        }

        // The smallest size that is suitable for a request. Empty if the request is too big, or if its size or alignment is zero. An alignment
        // that is not a power of two is not noticed.
        constexpr PoolSize find(uint64 size, uint64 alignment) const {
            const uint64 full = full_size(size, alignment);
            return full - 1 < max_size() ? PoolSize::at_least(full) : PoolSize{};
        }

        // Size of segments for a group in a chunk of the rca of the given size.
        constexpr uint64 segment_size_log2_of(uint32 group, uint64 chunk_size_log2) const {
            const uint64 wanted = group == 0 ? CUW4_EXP_TINY : group == 1 ? CUW4_EXP_SMALL : segment_size_log2;
            const uint64 least = chunk_size_log2 > PoolGroup::max_segments_log2 ? chunk_size_log2 - PoolGroup::max_segments_log2 : 0;
            const uint64 size = wanted < segment_size_log2 ? wanted : segment_size_log2;
            return size > least ? size : least;
        }

        uint64 max_size_log2{}; // the greatest power of two, half-steps are below it. Zero turns pools off
        uint64 segment_size_log2{}; // of the greatest group, others have smaller ones
    };

    // Returns the reason why the config is invalid, nullptr if it is valid. It does not tell if there
    // is place for the greatest size in a chunk of the rca, see SegmentLayout::fits_all.
    constexpr const char* pool_config_error(const PoolConfig& config) {
        if (config.max_size_log2 && (config.max_size_log2 < PoolSize::min_shift || config.max_size_log2 > PoolSize::max_shift)) {
            return "max_size_log2 is neither 0 nor in [5, 20]";
        }
        if (config.segment_size_log2 > conf_max_chunk_size_log2) {
            return "segment_size_log2 is greater than 30";
        }
        if (config.segment_size_log2 < config.max_size_log2) {
            return "segment_size_log2 is less than max_size_log2";
        }
        return nullptr;
    }

    // numbers in the messages above
    static_assert(PoolSize::min_shift == 5 && PoolSize::max_shift == 20 && conf_max_chunk_size_log2 == 30);
}
