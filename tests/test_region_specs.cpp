#include "cuw4/core/region_specs.hpp"

#include <algorithm>
#include <vector>

#include "common/checks.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/sys/vmem.hpp"

using namespace cuw4;

namespace {
    constexpr RcaDiagnostics no_diagnostics{};
    constexpr RcaDiagnostics with_shadow{.alloc_shadow = true};

    RcaConfig make_config(uint64 region, uint64 min_chunk, uint64 max_chunk, uint64 splits) {
        return {
            .region_size_log2 = region,
            .min_chunk_size_log2 = min_chunk,
            .max_chunk_size_log2 = max_chunk,
            .splits_log2 = splits,
            .page_size_log2 = 12,
        };
    }

    const std::vector<RcaConfig> small_configs{
        make_config(12, 12, 12, 0),
        make_config(16, 12, 12, 4),
        make_config(20, 12, 19, 0),
        make_config(20, 12, 16, 4),
        make_config(22, 14, 20, 2),
    };

    // Handles of all chunks by region and number, without formulas: from the big chunks to the small ones, one after another. As
    // many indexes as the last region has chunks are skipped at the beginning.
    std::vector<std::vector<uint32>> reference_handles(const RcaConfig& config) {
        std::vector<std::vector<uint32>> handles(config.max_chunk_size_log2 - config.min_chunk_size_log2 + 1);
        auto next = (uint32)(intpow2(config.region_size_log2) / intpow2(config.max_chunk_size_log2));
        for (uint64 region = handles.size(); region-- > 0;) {
            uint64 chunk_size = intpow2(config.min_chunk_size_log2 + region);
            for (uint64 offset = 0; offset < intpow2(config.region_size_log2); offset += chunk_size) {
                handles[region].push_back(next++);
            }
        }
        return handles;
    }
}

TEST(RegionSpecs, InvalidConfig) {
    testing::internal::CaptureStderr();
    EXPECT_FALSE(RegionSpecs::create({}, no_diagnostics));
    EXPECT_FALSE(RegionSpecs::create(make_config(20, 12, 20, 0), no_diagnostics));
    EXPECT_FALSE(RegionSpecs::create(make_config(19, 12, 16, 4), no_diagnostics));
    testing::internal::GetCapturedStderr();
}

TEST(RegionSpecs, ChunksTileRegions) {
    for (const RcaConfig& config : small_configs) {
        RegionSpecs specs = RegionSpecs::create(config, no_diagnostics);
        ASSERT_TRUE(specs);
        std::vector<std::vector<uint32>> handles = reference_handles(config);
        uint64 offset = 0;
        for (uint32 region = 0; region < specs.num_regions; region++) {
            uint64 chunk_size = intpow2(config.min_chunk_size_log2 + region);
            EXPECT_EQ(offset, region * intpow2(config.region_size_log2));
            for (uint32 chunk = 0; chunk < intpow2(config.region_size_log2) / chunk_size; chunk++) {
                uint32 handle = handles[region][chunk];
                for (uint64 inside : {uint64{0}, uint64{1}, chunk_size / 2, chunk_size - 1}) {
                    ChunkLocation location = specs.locate(offset + inside);
                    ASSERT_EQ(location.region, region);
                    ASSERT_EQ(location.chunk, chunk);
                    ASSERT_EQ(location.handle, handle);
                    ASSERT_EQ(specs.find_handle(offset + inside), handle);
                }
                ChunkLocation location = specs.locate_handle(handle);
                ASSERT_EQ(location.region, region);
                ASSERT_EQ(location.chunk, chunk);
                ASSERT_EQ(location.handle, handle);
                ASSERT_EQ(specs.chunk_offset(location), offset);
                ASSERT_TRUE(is_aligned(offset, chunk_size));
                offset += chunk_size;
            }
        }
        EXPECT_EQ(specs.num_handles(), handles[0].back() + 1);
        EXPECT_EQ(specs.regions_size(), offset);
        EXPECT_EQ(specs.shadows_size, 0u);
    }
}

// Every config that is allowed, only the borders of regions, splits and chunks.
TEST(RegionSpecs, BordersOfAllConfigs) {
    for (uint64 min_chunk = 12; min_chunk <= conf_max_chunk_size_log2; min_chunk++) {
        for (uint64 max_chunk = min_chunk; max_chunk <= std::min(min_chunk + 7, conf_max_chunk_size_log2); max_chunk++) {
            for (uint64 splits = 0; splits <= conf_max_splits_log2; splits++) {
                for (uint64 region_size = max_chunk + splits; region_size <= conf_max_region_size_log2; region_size++) {
                    RegionSpecs specs = RegionSpecs::create(make_config(region_size, min_chunk, max_chunk, splits), no_diagnostics);
                    ASSERT_TRUE(specs);
                    // from the first index that is used to the end of the array
                    uint64 next_handle = intpow2(region_size - max_chunk);
                    for (auto region = (uint32)specs.num_regions; region-- > 0;) {
                        uint64 chunk_size = intpow2(min_chunk + region);
                        uint64 num_chunks = intpow2(region_size) / chunk_size;
                        ASSERT_EQ(specs.first_handle(region, 0), next_handle);
                        for (uint64 split = 0; split < intpow2(splits); split++) {
                            uint64 split_size = num_chunks / intpow2(splits);
                            uint64 first = split * split_size;
                            for (uint64 chunk : {first, first + split_size / 2, first + split_size - 1}) {
                                uint64 offset = region * intpow2(region_size) + chunk * chunk_size;
                                for (uint64 inside : {uint64{0}, chunk_size - 1}) {
                                    ChunkLocation location = specs.locate(offset + inside);
                                    ASSERT_EQ(location.region, region);
                                    ASSERT_EQ(location.chunk, chunk);
                                    ASSERT_EQ(location.handle, next_handle + chunk);
                                }
                                ChunkLocation location = specs.locate_handle((uint32)(next_handle + chunk));
                                ASSERT_EQ(location.region, region);
                                ASSERT_EQ(specs.chunk_offset(location), offset);
                                ASSERT_EQ(specs.split(location), split);
                            }
                        }
                        next_handle += num_chunks;
                    }
                    ASSERT_EQ(specs.num_handles(), next_handle);
                    ASSERT_LE(next_handle, uint64{1} << 31);
                }
            }
        }
    }
}

TEST(RegionSpecs, SplitsTileRegions) {
    for (const RcaConfig& config : small_configs) {
        RegionSpecs specs = RegionSpecs::create(config, no_diagnostics);
        std::vector<std::vector<uint32>> handles = reference_handles(config);
        for (uint32 region = 0; region < specs.num_regions; region++) {
            uint32 handle = handles[region].front();
            for (uint32 split = 0; split < specs.num_splits(); split++) {
                ASSERT_EQ(specs.first_handle(region, split), handle);
                ASSERT_LT(handle, specs.first_handle(region, split + 1));
                for (; handle < specs.first_handle(region, split + 1); handle++) {
                    ASSERT_EQ(specs.split(specs.locate_handle(handle)), split);
                }
            }
            EXPECT_EQ(handle, handles[region].back() + 1);
        }
    }
}

TEST(RegionSpecs, ShadowsTileMemory) {
    for (const RcaConfig& config : small_configs) {
        RegionSpecs specs = RegionSpecs::create(config, with_shadow);
        ASSERT_TRUE(specs);
        // 8 bytes per 32
        auto shadow_size = [&](uint32 region) {
            return std::max(intpow2(specs.chunk_size_log2(region)) / 4, vmem_page_size());
        };
        const uint64 region_shadows_size = intpow2(specs.num_chunks_log2(0)) * shadow_size(0);
        for (uint32 region = 0; region < specs.num_regions; region++) {
            uint64 offset = region * region_shadows_size;
            ASSERT_EQ(intpow2(specs.shadow_size_log2(region)), shadow_size(region));
            for (uint32 chunk = 0; chunk < intpow2(specs.num_chunks_log2(region)); chunk++) {
                ASSERT_EQ(specs.shadow_offset({region, chunk, 0}), offset);
                offset += shadow_size(region);
            }
            ASSERT_LE(offset, (region + 1) * region_shadows_size);
            // there are gaps only if a quarter of the smallest chunk is less than a page
            if (config.min_chunk_size_log2 >= 14) {
                ASSERT_EQ(offset, (region + 1) * region_shadows_size);
            }
        }
        EXPECT_EQ(specs.shadows_size, specs.num_regions * region_shadows_size);
    }
}

TEST(RegionSpecs, FindRegion) {
    RegionSpecs specs = RegionSpecs::create(make_config(22, 14, 18, 2), no_diagnostics);
    ASSERT_EQ(specs.num_regions, 5u);
    for (uint64 size : {uint64{0}, uint64{1}, uint64{2}, intpow2(uint64{13}) + 1}) {
        EXPECT_EQ(specs.find_region(size), 0u) << size;
    }
    for (uint32 region = 0; region < specs.num_regions; region++) {
        uint64 chunk_size = intpow2(specs.chunk_size_log2(region));
        EXPECT_EQ(specs.find_region(chunk_size - 1), region);
        EXPECT_EQ(specs.find_region(chunk_size), region);
        EXPECT_EQ(specs.find_region(chunk_size + 1), region + 1);
    }
    EXPECT_EQ(specs.find_region(intpow2(uint64{63})), 5u);
    EXPECT_EQ(specs.find_region(intpow2(uint64{63}) + 1), 5u);
    EXPECT_EQ(specs.find_region(~uint64{0}), 5u);
}

// the greatest config that is allowed: nothing overflows
TEST(RegionSpecs, GreatestConfig) {
    constexpr uint64 region_size = uint64{1} << conf_max_region_size_log2;
    RegionSpecs specs = RegionSpecs::create(make_config(conf_max_region_size_log2, 12, 19, 4), with_shadow);
    ASSERT_TRUE(specs);
    EXPECT_EQ(specs.regions_size(), 8 * region_size);
    // region_size / 2^12 + region_size / 2^13 + ... + region_size / 2^19, and the last one once again, it is not used
    EXPECT_EQ(specs.num_handles(), region_size >> 11);
    // a page per chunk of 4 KiB, other regions have as much
    EXPECT_EQ(specs.shadows_size, 8 * region_size);

    ChunkLocation greatest = specs.locate(region_size - 1);
    EXPECT_EQ(greatest.region, 0u);
    EXPECT_EQ(greatest.handle, specs.num_handles() - 1);
    EXPECT_EQ(specs.locate_handle(greatest.handle).chunk, greatest.chunk);

    ChunkLocation last = specs.locate(specs.regions_size() - 1);
    EXPECT_EQ(last.region, 7u);
    EXPECT_EQ(last.chunk, (region_size >> 19) - 1);
    EXPECT_EQ(last.handle, (region_size >> 18) - 1);
    EXPECT_EQ(specs.chunk_offset(last), specs.regions_size() - (uint64{1} << 19));
    EXPECT_EQ(specs.shadow_offset(last), 7 * region_size + region_size / 4 - (uint64{1} << 17));
    EXPECT_EQ(specs.split(last), 15u);
    EXPECT_EQ(specs.first_handle(7, 16), region_size >> 18);
    EXPECT_EQ(specs.first_handle(0, 16), specs.num_handles());
}

TEST(RegionSpecsDeathTest, InvalidLocation) {
    RegionSpecs specs = RegionSpecs::create(make_config(16, 12, 13, 0), no_diagnostics);
    EXPECT_ASSERT(specs.locate(specs.regions_size()), "offset is out of regions");
    EXPECT_ASSERT(specs.locate_handle(0), "invalid handle");
    EXPECT_ASSERT(specs.locate_handle(7), "invalid handle");
    EXPECT_ASSERT(specs.locate_handle(32), "invalid handle");
}

TEST(RegionSpecs, NumSlots) {
    // chunks from 2 to 64 MiB, as in the default config
    RcaConfig config = make_config(36, 21, 26, 4);
    auto num_slots = [&](uint64 cache_size_log2) {
        config.region_cache_size_log2 = cache_size_log2;
        RegionSpecs specs = RegionSpecs::create(config, no_diagnostics);
        std::vector<uint32> slots;
        for (uint32 region = 0; region < specs.num_regions; region++) {
            slots.push_back(specs.num_slots(region));
        }
        return slots;
    };
    EXPECT_EQ(num_slots(0), (std::vector<uint32>{0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(num_slots(20), (std::vector<uint32>{0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(num_slots(21), (std::vector<uint32>{1, 0, 0, 0, 0, 0}));
    EXPECT_EQ(num_slots(24), (std::vector<uint32>{4, 4, 2, 1, 0, 0}));
    EXPECT_EQ(num_slots(30), (std::vector<uint32>{4, 4, 4, 4, 4, 4}));
}
