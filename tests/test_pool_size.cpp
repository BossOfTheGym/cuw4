#include "cuw4/core/pool_size.hpp"

#include <algorithm>
#include <bit>
#include <set>

#include "common/checks.hpp"

using namespace cuw4;

namespace {
    constexpr uint64 max_size = uint64{1} << PoolSize::max_shift;

    // by definition: tries all sizes
    PoolSize search(const PoolConfig& config, uint64 size, uint64 alignment) {
        PoolSize best;
        for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
            const PoolSize candidate{i};
            if (config.max_size_log2 && candidate.size() <= intpow2(config.max_size_log2) && candidate.size() >= size
                && candidate.size() % alignment == 0 && (!best || candidate.size() < best.size())) {
                best = candidate;
            }
        }
        return best;
    }

    void expect_same(const PoolConfig& config, uint64 size, uint64 alignment) {
        const PoolSize found = config.find(size, alignment);
        ASSERT_EQ(found.index, search(config, size, alignment).index)
            << "size " << size << ", alignment " << alignment << ", limit " << config.max_size_log2;
        ASSERT_TRUE(!found || found.alignment() >= alignment) << "size " << size << ", alignment " << alignment;
    }

    template<class Function>
    void for_all_limits(Function&& function) {
        for (uint64 limit = 0; limit <= PoolSize::max_shift; limit = limit ? limit + 1 : PoolSize::min_shift) {
            function(PoolConfig{limit, 30});
        }
    }
}

TEST(PoolSize, AllSizes) {
    std::set<uint64> sizes;
    for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
        const PoolSize size{i};
        EXPECT_TRUE(size);
        EXPECT_TRUE((size.half() ? PoolSize::half_step(size.shift()) : PoolSize::power(size.shift())) == size);
        EXPECT_TRUE(PoolSize::at_least(size.size()) == size);
        EXPECT_EQ(size.size(), uint64{size.half() ? 3u : 1u} << size.shift());
        EXPECT_EQ(size.size() % size.alignment(), 0u);
        EXPECT_NE(size.size() % (2 * size.alignment()), 0u);
        EXPECT_GE(size.alignment(), conf_min_alignment);
        EXPECT_EQ(size.half(), !is_pow2(size.size()));
        sizes.insert(size.size());
        for (uint8 j = 0; j < PoolSize::num_sizes; j++) {
            EXPECT_EQ(size == PoolSize{j}, i == j);
        }
    }
    EXPECT_EQ(sizes.size(), PoolSize::num_sizes);
    EXPECT_EQ(*sizes.begin(), conf_min_alloc_size);
    EXPECT_EQ(*sizes.rbegin(), max_size);
    EXPECT_FALSE(PoolSize{});
}

TEST(PoolSize, ConfigError) {
    EXPECT_EQ(pool_config_error({5, 7}), nullptr);
    EXPECT_EQ(pool_config_error({20, 20}), nullptr);
    EXPECT_EQ(pool_config_error({0, 0}), nullptr);
    EXPECT_EQ(pool_config_error({12, 30}), nullptr);
    EXPECT_NE(pool_config_error({4, 18}), nullptr);
    EXPECT_NE(pool_config_error({21, 25}), nullptr);
    EXPECT_NE(pool_config_error({12, 11}), nullptr);
    EXPECT_NE(pool_config_error({12, 31}), nullptr);
}

TEST(PoolSize, HasTheSizesBelowLimit) {
    for_all_limits([](const PoolConfig& config) {
        EXPECT_EQ(config.enabled(), config.max_size_log2 != 0);
        uint64 greatest = 0;
        for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
            const PoolSize size{i};
            EXPECT_EQ(config.has(size), config.enabled() && size.size() <= intpow2(config.max_size_log2)) << i;
            greatest = config.has(size) ? std::max(greatest, size.size()) : greatest;
        }
        EXPECT_EQ(config.max_size(), greatest);
    });
}

TEST(PoolSize, FullSize) {
    for (uint64 alignment = 1; alignment <= 1 << 13; alignment *= 2) {
        for (uint64 size = 1; size <= (1 << 14) + 1; size++) {
            ASSERT_EQ(full_size(size, alignment), align(size, std::max(alignment, conf_min_alignment))) << size << " " << alignment;
        }
    }
    EXPECT_EQ(full_size(0, 16), 0u);
    EXPECT_EQ(full_size(16, 0), 0u);
    EXPECT_EQ(full_size(~uint64{}, 16), 0u);
    EXPECT_EQ(full_size(~uint64{} - 5000, uint64{1} << 63), 0u);
}

// Every limit, every alignment, sizes next to every place where the result may change.
TEST(PoolSize, FindWithAllLimits) {
    std::set<uint64> sizes{1, max_size + 1, uint64{1} << 63, ~uint64{} - 5000, ~uint64{} - 31, ~uint64{} - 1, ~uint64{}};
    for (uint32 shift = 0; shift < 24; shift++) {
        for (uint64 size : {uint64{1} << shift, uint64{3} << shift}) {
            sizes.insert({size - 1 ? size - 1 : 1, size, size + 1});
        }
    }
    for_all_limits([&](const PoolConfig& config) {
        for (uint32 alignment_log2 = 0; alignment_log2 < 64; alignment_log2++) {
            for (uint64 size : sizes) {
                ASSERT_NO_FATAL_FAILURE(expect_same(config, size, intpow2<uint64>(alignment_log2)));
            }
        }
    });
}

// all sizes up to the limit and the next one, the limit of the alignment is above the limit of sizes
TEST(PoolSize, FindEverySize) {
    for (uint64 limit : {5, 6, 7, 12, 15, 16}) {
        for (uint64 alignment = 1; alignment <= intpow2(limit + 1); alignment *= 2) {
            for (uint64 size = 1; size <= intpow2(limit) + 1; size++) {
                ASSERT_NO_FATAL_FAILURE(expect_same({limit, 18}, size, alignment));
            }
        }
    }
}

// Whoever asks does not check anything before.
TEST(PoolSize, UnusualRequests) {
    for_all_limits([](const PoolConfig& config) {
        for (uint64 alignment = 1; alignment; alignment *= 2) {
            EXPECT_FALSE(config.find(0, alignment)) << alignment;
            EXPECT_FALSE(config.find(~uint64{}, alignment)) << alignment;
            EXPECT_FALSE(config.find(~uint64{} - alignment + 1, alignment)) << alignment;
        }
        for (uint64 size : {uint64{0}, uint64{1}, uint64{32}, uint64{100}, max_size, ~uint64{}}) {
            EXPECT_FALSE(config.find(size, 0)) << size;
            EXPECT_FALSE(config.find(size, 2 * max_size)) << size;
            EXPECT_FALSE(config.find(size, uint64{1} << 63)) << size;
        }
        // any alignment gives something that exists
        for (uint64 alignment : {3, 33, 48, 96, 100, 4097}) {
            const PoolSize found = config.find(100, alignment);
            EXPECT_TRUE(!found || (config.has(found) && found.size() >= 100)) << alignment;
        }
    });
}

TEST(PoolSizeDeathTest, AtLeastMisuse) {
    for (uint64 full : {uint64{0}, uint64{31}, uint64{48}, max_size + 32}) {
        EXPECT_ASSERT((void)PoolSize::at_least(full), "invalid full size");
    }
}
