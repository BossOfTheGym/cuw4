#include "cuw4/core/pool_size.hpp"

#include <algorithm>
#include <bit>
#include <set>

#include "common/checks.hpp"

using namespace cuw4;

namespace {
    constexpr uint64 max_size = uint64{3} << PoolSize::max_shift;

    // by definition: tries all sizes
    PoolSize search(const PoolConfig& config, uint64 size, uint64 alignment) {
        PoolSize best;
        for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
            const PoolSize candidate{i};
            const uint64 limit = candidate.half() ? config.max_half_size_log2 : config.max_size_log2;
            if (candidate.size() <= intpow2(limit) && limit && candidate.size() >= size && candidate.size() % alignment == 0
                && (!best || candidate.size() < best.size())) {
                best = candidate;
            }
        }
        return best;
    }

    void expect_same(const PoolConfig& config, uint64 size, uint64 alignment) {
        ASSERT_EQ(config.find(size, alignment).index, search(config, size, alignment).index)
            << "size " << size << ", alignment " << alignment << ", limits " << config.max_size_log2 << " and "
            << config.max_half_size_log2;
    }
}

TEST(PoolSize, AllSizes) {
    std::set<uint64> sizes;
    for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
        const PoolSize size{i};
        EXPECT_TRUE(size);
        EXPECT_TRUE(PoolSize::create(size.shift(), size.half()) == size);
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
    EXPECT_EQ(pool_config_error({5, 7, 7}), nullptr);
    EXPECT_EQ(pool_config_error({20, 22, 22}), nullptr);
    EXPECT_EQ(pool_config_error({0, 0, 0}), nullptr);
    EXPECT_EQ(pool_config_error({0, 12, 30}), nullptr);
    EXPECT_NE(pool_config_error({4, 12, 18}), nullptr);
    EXPECT_NE(pool_config_error({21, 12, 25}), nullptr);
    EXPECT_NE(pool_config_error({12, 6, 18}), nullptr);
    EXPECT_NE(pool_config_error({12, 23, 25}), nullptr);
    EXPECT_NE(pool_config_error({12, 12, 11}), nullptr);
    EXPECT_NE(pool_config_error({5, 12, 11}), nullptr);
    EXPECT_NE(pool_config_error({12, 12, 31}), nullptr);
}

TEST(PoolSize, HasTheSizesBelowLimits) {
    for (uint64 limit : {0, 5, 12, 20}) {
        for (uint64 half_limit : {0, 7, 12, 22}) {
            const PoolConfig config{limit, half_limit, 30};
            EXPECT_EQ(config.enabled(), limit || half_limit);
            for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
                const PoolSize size{i};
                EXPECT_EQ(config.has(size), size.size() <= intpow2(size.half() ? half_limit : limit)) << i;
            }
        }
    }
}

// Every pair of limits, every alignment, sizes next to every place where the result may change.
TEST(PoolSize, FindWithAllLimits) {
    std::set<uint64> sizes{1, max_size + 1, uint64{1} << 63, ~uint64{} - 1, ~uint64{}};
    for (uint32 shift = 0; shift < 24; shift++) {
        for (uint64 size : {uint64{1} << shift, uint64{3} << shift}) {
            sizes.insert({size - 1 ? size - 1 : 1, size, size + 1});
        }
    }
    for (uint64 limit = 0; limit <= PoolSize::max_shift; limit = limit ? limit + 1 : PoolSize::min_shift) {
        for (uint64 half_limit = 0; half_limit <= PoolSize::max_shift + 2; half_limit = half_limit ? half_limit + 1 : 7) {
            for (uint32 alignment_log2 = 0; alignment_log2 < 64; alignment_log2 += alignment_log2 < 23 ? 1 : 8) {
                for (uint64 size : sizes) {
                    ASSERT_NO_FATAL_FAILURE(expect_same({limit, half_limit, 30}, size, intpow2<uint64>(alignment_log2)));
                }
            }
        }
    }
}

TEST(PoolSize, FindEverySize) {
    for (const PoolConfig& config : {PoolConfig{12, 12, 18}, {14, 14, 18}, {15, 15, 18}, {12, 0, 18}, {0, 12, 18}, {10, 14, 18}, {14, 10, 18}}) {
        for (uint32 alignment_log2 = 0; alignment_log2 <= 15; alignment_log2++) {
            for (uint64 size = 1; size <= (1 << 15) + 1; size++) {
                ASSERT_NO_FATAL_FAILURE(expect_same(config, size, intpow2<uint64>(alignment_log2)));
            }
        }
    }
}

TEST(PoolSize, MaxSize) {
    for (uint64 max : {0, 5, 7, 12, 20}) {
        for (uint64 max_half : {0, 7, 12, 13, 14, 22}) {
            const PoolConfig config{.max_size_log2 = max, .max_half_size_log2 = max_half, .segment_size_log2 = 22};
            uint64 expected = 0;
            for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
                if (config.has(PoolSize{i})) {
                    expected = std::max<uint64>(expected, PoolSize{i}.size());
                }
            }
            EXPECT_EQ(config.max_size(), expected) << max << " " << max_half;
            if (expected) {
                EXPECT_EQ(config.find(expected, 1).size(), expected);
                EXPECT_FALSE(config.find(expected + 1, 1));
            }
        }
    }
}

// The table never disagrees with the definition. What it does not know is only what it is not supposed to know.
TEST(PoolSize, Table) {
    for (const PoolConfig& config : {PoolConfig{12, 12, 18}, {14, 14, 18}, {12, 0, 18}, {0, 12, 18}, {10, 14, 18}, {14, 10, 18}, {15, 15, 18}, {5, 7, 18}, {}}) {
        for (uint64 max_alignment : {32, 256, 4096, 8192}) {
            const PoolSizeTable table = PoolSizeTable::create(config, max_alignment);
            for (uint32 alignment_log2 = 0; alignment_log2 <= 15; alignment_log2++) {
                const uint64 alignment = intpow2<uint64>(alignment_log2);
                for (uint64 size = 1; size <= (1 << 14) + 1; size++) {
                    const PoolSize found = table.find(size, alignment);
                    if (found) {
                        ASSERT_LE(alignment, max_alignment) << size;
                        ASSERT_EQ(found.index, search(config, size, alignment).index) << "size " << size << ", alignment " << alignment;
                    } else if (alignment <= 32 && size <= intpow2(PoolSizeTable::max_size_log2)) {
                        // the alignment is not a restriction, so only what pools do not have is missing
                        ASSERT_FALSE(config.max_size_log2 && size <= intpow2(config.max_size_log2)) << size;
                    }
                }
                EXPECT_FALSE(table.find(0, alignment));
            }
            EXPECT_FALSE(table.find(~uint64{}, 32));
            EXPECT_FALSE(table.find(32, 0));
            EXPECT_FALSE(table.find(0, 0));
            EXPECT_FALSE(table.find(32, uint64{1} << 63));
        }
    }
}

// The hot path: every request up to the size of the table that pools have a size for. The alignment has a limit that is less than the sizes.
TEST(PoolSize, TableIsComplete) {
    for (const PoolConfig& config : {PoolConfig{12, 12, 18}, {14, 14, 18}}) {
        const PoolSizeTable table = PoolSizeTable::create(config, 4096);
        for (uint64 alignment = 1; alignment <= 4096; alignment *= 2) {
            for (uint64 size = 1; size <= intpow2(config.max_size_log2); size++) {
                ASSERT_EQ(table.find(size, alignment).index, config.find(size, alignment).index) << size << ' ' << alignment;
                ASSERT_TRUE(table.find(size, alignment));
            }
        }
        for (uint64 size = 1; size <= intpow2(config.max_size_log2); size++) {
            ASSERT_FALSE(table.find(size, 8192)) << size;
        }
    }
}

TEST(PoolSizeDeathTest, FindMisuse) {
    const PoolConfig config{12, 12, 18};
    EXPECT_ASSERT((void)config.find(0, 32), "size is zero");
    EXPECT_ASSERT((void)config.find(32, 0), "invalid alignment");
    EXPECT_ASSERT((void)config.find(32, 48), "invalid alignment");
}
