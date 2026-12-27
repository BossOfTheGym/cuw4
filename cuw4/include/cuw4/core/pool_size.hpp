#pragma once

// Sizes of chunks that pools give out. There are two sets, the limit of each one is set separately:
//
//     powers of two     1 << shift        32, 64, 128, ...
//     half-steps        3 << shift        96, 192, 384, ...       each is 3/4 of a power of two
//
// The shift is at least 5 in both, so a chunk is aligned to 1 << shift if it lies at a multiple of its size from an aligned address.
// There is no size 48: its alignment would be less than the minimum.

#include <array>
#include <bit>
#include <iterator>

#include "cuw4/base/bits.hpp"
#include "cuw4/base/conf.hpp"

namespace cuw4 {
    struct PoolSize {
        static constexpr uint32 min_shift = 5;
        static constexpr uint32 max_shift = 20;
        static constexpr uint32 num_shifts = max_shift - min_shift + 1;
        static constexpr uint32 num_sizes = 2 * num_shifts;

        static constexpr PoolSize create(uint32 shift, bool half) {
            CUW4_ASSERT(min_shift <= shift && shift <= max_shift, "invalid shift");
            return {(uint8)(shift - min_shift + (half ? num_shifts : 0))};
        }

        constexpr bool operator==(const PoolSize&) const = default;

        constexpr explicit operator bool() const {
            return index < num_sizes;
        }

        constexpr bool half() const {
            return index >= num_shifts;
        }

        constexpr uint32 shift() const {
            return min_shift + index % num_shifts;
        }

        constexpr uint64 size() const {
            return sizes_[index];
        }

        constexpr uint64 alignment() const {
            return uint64{1} << shift();
        }

        // a load is shorter than the computation, every operation counts bytes
        static constexpr std::array<uint32, num_sizes> sizes_ = [] {
            std::array<uint32, num_sizes> sizes{};
            for (uint32 i = 0; i < num_shifts; i++) {
                sizes[i] = uint32{1} << (min_shift + i);
                sizes[num_shifts + i] = uint32{3} << (min_shift + i);
            }
            return sizes;
        }();

        uint8 index{num_sizes}; // powers of two first, then half-steps. num_sizes means no size
    };

    static_assert(sizeof(PoolSize) == 1);
    static_assert(conf_min_alloc_size == 1 << PoolSize::min_shift && conf_min_alignment == 1 << PoolSize::min_shift);

    // Describes all segment pools of an allocator. A limit is a power of two that sizes of the set do not exceed, zero turns the set off.
    struct PoolConfig {
        constexpr bool enabled() const {
            return max_size_log2 || max_half_size_log2;
        }

        constexpr bool has(PoolSize size) const;

        // the greatest size, zero if there are none
        constexpr uint64 max_size() const {
            const uint64 size = max_size_log2 ? intpow2(max_size_log2) : 0;
            const uint64 half_size = max_half_size_log2 ? 3 * intpow2(max_half_size_log2 - 2) : 0;
            return size > half_size ? size : half_size;
        }

        // The smallest size of both sets that is suitable for the size and the alignment, empty if there is none. The size must not
        // be zero, the alignment is any power of two.
        constexpr PoolSize find(uint64 size, uint64 alignment) const;

        uint64 max_size_log2{};
        uint64 max_half_size_log2{}; // the greatest half-step is 3/4 of this power of two
        uint64 segment_size_log2{};
    };

    // Returns the reason why the config is invalid, nullptr if it is valid. It does not tell if there
    // is place for the greatest size in a chunk of the rca, see SegmentLayout::fits_all.
    constexpr const char* pool_config_error(const PoolConfig& config) {
        if (config.max_size_log2 && (config.max_size_log2 < PoolSize::min_shift || config.max_size_log2 > PoolSize::max_shift)) {
            return "max_size_log2 is neither 0 nor in [5, 20]";
        }
        if (config.max_half_size_log2
            && (config.max_half_size_log2 < PoolSize::min_shift + 2 || config.max_half_size_log2 > PoolSize::max_shift + 2)) {
            return "max_half_size_log2 is neither 0 nor in [7, 22]";
        }
        if (config.segment_size_log2 > conf_max_chunk_size_log2) {
            return "segment_size_log2 is greater than 30";
        }
        if (config.segment_size_log2 < config.max_size_log2) {
            return "segment_size_log2 is less than max_size_log2";
        }
        if (config.segment_size_log2 < config.max_half_size_log2) {
            return "segment_size_log2 is less than max_half_size_log2";
        }
        return nullptr;
    }

    // Answers of PoolConfig::find for small requests, computed in advance: the hot path of every operation. Everything that is not usual
    // gives an empty size, then the request has to be looked at in detail:
    // * size zero, alignment zero, alignment above the limit;
    // * requests that are too big for the table or for the pools, and those where the size and the alignment together do not tell the answer.
    // An alignment that is not a power of two is not noticed.
    // A request for exactly 8 KiB shares its entry with an alignment of 8 KiB, which may be above the limit. Such entries are marked, only they
    // need a look at the alignment, so other sizes do not pay for it.
    struct PoolSizeTable {
        static constexpr uint64 max_size_log2 = 14;

        static constexpr PoolSizeTable create(const PoolConfig& config, uint64 max_alignment);

        constexpr PoolSize find(uint64 size, uint64 alignment) const {
            const uint64 index = ((size - 1) | (alignment - 1)) >> PoolSize::min_shift;
            if (index >= std::size(sizes)) [[unlikely]] {
                return {};
            }
            const PoolSize found = sizes[index];
            if (found) [[likely]] {
                return found;
            }
            return found.index >= mark && alignment <= max_alignment ? PoolSize{(uint8)(found.index - mark)} : PoolSize{};
        }

        static constexpr uint8 mark = 2 * PoolSize::num_sizes; // added to the index of a size, no size has such an index

        uint64 max_alignment{};
        PoolSize sizes[1 << (max_size_log2 - PoolSize::min_shift)]{};
    };

    // numbers in the messages above
    static_assert(PoolSize::min_shift == 5 && PoolSize::max_shift == 20 && conf_max_chunk_size_log2 == 30);

    constexpr bool PoolConfig::has(PoolSize size) const {
        return size.half() ? size.shift() + 2 <= max_half_size_log2 : size.shift() <= max_size_log2;
    }

    // Let 1 << k be the least power of two that is suitable. There is only one half-step between it and the previous power of two,
    // 3 << (k - 2). It is suitable if size - 1 is less than it and alignment - 1 is less than 1 << (k - 2), that is if the two highest bits
    // of both numbers together are 10 and not 11. They are 11 if k is 5 or 6: there are no such half-steps.
    // The next half-steps matter only if powers of two are over. The usual case has no branches that depend on the size.
    constexpr PoolSize PoolConfig::find(uint64 size, uint64 alignment) const {
        CUW4_ASSERT(size, "size is zero");
        CUW4_ASSERT(is_alignment(alignment), "invalid alignment");
        const uint64 bits = (size - 1) | (alignment - 1) | (conf_min_alloc_size - 1);
        const uint64 k = std::bit_width(bits);
        const bool half = (bits >> (k - 2) == 2) & (k <= max_half_size_log2);
        if (k <= max_size_log2 || half) [[likely]] {
            return {(uint8)(k - PoolSize::min_shift + half * (PoolSize::num_shifts - 2))};
        }
        const uint64 shift = k > PoolSize::min_shift && alignment <= uint64{1} << (k - 1) ? k - 1 : k;
        return shift + 2 <= max_half_size_log2 ? PoolSize::create((uint32)shift, true) : PoolSize{};
    }

    constexpr PoolSizeTable PoolSizeTable::create(const PoolConfig& config, uint64 max_alignment) {
        PoolSizeTable table;
        table.max_alignment = max_alignment;
        for (uint64 i = 0; i < std::size(table.sizes); i++) {
            // the greatest size of the entry and the greatest alignment that leads to it
            const uint64 size = (i + 1) << PoolSize::min_shift;
            const uint64 alignment = uint64{1} << std::countr_one(size - 1);
            const bool allowed = alignment <= max_alignment;
            const PoolSize found = config.find(size, 1);
            if (found && found == config.find(size, allowed ? alignment : max_alignment)) {
                table.sizes[i] = allowed ? found : PoolSize{(uint8)(found.index + mark)};
            }
        }
        return table;
    }
}
