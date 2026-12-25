#include "cuw4/core/region_specs.hpp"

#include <algorithm>
#include <vector>

#include "common/checks.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/sys/vmem.hpp"

using namespace cuw4;

namespace {
    constexpr RcaDiagnostics no_diagnostics{};

    RcaConfig make_config(uint64 region, uint64 min_chunk, uint64 max_chunk, uint64 splits) {
        return {
            .region_size_log2 = region,
            .min_chunk_size_log2 = min_chunk,
            .max_chunk_size_log2 = max_chunk,
            .splits_log2 = splits,
            .page_size_log2 = 12,
        };
    }

    RcaDiagnostics make_diagnostics(uint64 alloc_size_log2) {
        return {.arena_shadow = true, .shadow_alloc_size_log2 = alloc_size_log2};
    }

    const std::vector<RcaConfig> small_configs{
        make_config(12, 12, 12, 0),
        make_config(16, 12, 12, 4),
        make_config(20, 12, 19, 0),
        make_config(20, 12, 16, 4),
        make_config(22, 14, 20, 2),
    };
}

TEST(RegionSpecs, InvalidConfig) {
    testing::internal::CaptureStderr();
    EXPECT_FALSE(RegionSpecs::create({}, no_diagnostics));
    EXPECT_FALSE(RegionSpecs::create(make_config(20, 12, 20, 0), no_diagnostics));
    EXPECT_FALSE(RegionSpecs::create(make_config(19, 12, 16, 4), no_diagnostics));
    EXPECT_FALSE(RegionSpecs::create(make_config(20, 12, 16, 4), make_diagnostics(4)));
    EXPECT_FALSE(RegionSpecs::create(make_config(20, 12, 16, 4), make_diagnostics(31)));
    EXPECT_FALSE(RegionSpecs::create(make_config(20, 12, 16, 4), make_diagnostics(~uint64{0})));
    testing::internal::GetCapturedStderr();
    // the value is not used if the shadow is off
    EXPECT_TRUE(RegionSpecs::create(make_config(20, 12, 16, 4), {.arena_shadow = false, .shadow_alloc_size_log2 = 100}));
}

TEST(RegionSpecs, ChunksTileRegions) {
    for (const RcaConfig& config : small_configs) {
        RegionSpecs specs = RegionSpecs::create(config, no_diagnostics);
        ASSERT_TRUE(specs);
        uint32 handle = 0;
        uint64 offset = 0;
        for (uint32 region = 0; region < specs.num_regions; region++) {
            uint64 chunk_size = intpow2(config.min_chunk_size_log2 + region);
            EXPECT_EQ(offset, region * intpow2(config.region_size_log2));
            for (uint32 chunk = 0; chunk < intpow2(config.region_size_log2) / chunk_size; chunk++) {
                for (uint64 inside : {uint64{0}, uint64{1}, chunk_size / 2, chunk_size - 1}) {
                    ChunkLocation location = specs.locate(offset + inside);
                    ASSERT_EQ(location.region, region);
                    ASSERT_EQ(location.chunk, chunk);
                    ASSERT_EQ(location.handle, handle);
                }
                ChunkLocation location = specs.locate_handle(region, handle);
                ASSERT_EQ(location.region, region);
                ASSERT_EQ(location.chunk, chunk);
                ASSERT_EQ(location.handle, handle);
                ASSERT_EQ(specs.chunk_offset(location), offset);
                ASSERT_TRUE(is_aligned(offset, chunk_size));
                handle++;
                offset += chunk_size;
            }
        }
        EXPECT_EQ(specs.num_handles, handle);
        EXPECT_EQ(specs.regions_size(), offset);
        EXPECT_EQ(specs.shadows_size, 0u);
    }
}

TEST(RegionSpecs, SplitsTileRegions) {
    for (const RcaConfig& config : small_configs) {
        RegionSpecs specs = RegionSpecs::create(config, no_diagnostics);
        uint32 handle = 0;
        for (uint32 region = 0; region < specs.num_regions; region++) {
            for (uint32 split = 0; split < specs.num_splits(); split++) {
                ASSERT_EQ(specs.first_handle(region, split), handle);
                ASSERT_LT(handle, specs.first_handle(region, split + 1));
                for (; handle < specs.first_handle(region, split + 1); handle++) {
                    ASSERT_EQ(specs.split(specs.locate_handle(region, handle)), split);
                }
            }
        }
        EXPECT_EQ(handle, specs.num_handles);
    }
}

TEST(RegionSpecs, ShadowsTileMemory) {
    for (const RcaConfig& config : small_configs) {
        for (uint64 alloc_size_log2 : {5, 6, 14}) {
            RegionSpecs specs = RegionSpecs::create(config, make_diagnostics(alloc_size_log2));
            ASSERT_TRUE(specs);
            uint64 offset = 0;
            for (uint32 region = 0; region < specs.num_regions; region++) {
                // 8 bytes per assumed allocation
                uint64 records_size = divpow2(intpow2(specs.chunk_size_log2(region)), alloc_size_log2) * 8;
                uint64 shadow_size = std::max(records_size, vmem_page_size());
                ASSERT_EQ(intpow2((uint64)specs.regions[region].shadow_size_log2), shadow_size);
                for (uint32 chunk = 0; chunk < intpow2(specs.num_chunks_log2(region)); chunk++) {
                    ASSERT_EQ(specs.shadow_offset({region, chunk, 0}), offset);
                    offset += shadow_size;
                }
            }
            EXPECT_EQ(specs.shadows_size, offset);
        }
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
    RegionSpecs specs = RegionSpecs::create(make_config(conf_max_region_size_log2, 12, 19, 4), make_diagnostics(5));
    ASSERT_TRUE(specs);
    EXPECT_EQ(specs.regions_size(), 8 * region_size);
    // region_size / 2^12 + region_size / 2^13 + ... + region_size / 2^19
    EXPECT_EQ(specs.num_handles, (region_size >> 11) - (region_size >> 19));
    // a page per chunk of 4 and 8 KiB, a quarter of the size for others
    EXPECT_EQ(specs.shadows_size, region_size + region_size / 2 + 6 * (region_size / 4));

    ChunkLocation last = specs.locate(specs.regions_size() - 1);
    EXPECT_EQ(last.region, 7u);
    EXPECT_EQ(last.chunk, (region_size >> 19) - 1);
    EXPECT_EQ(last.handle, specs.num_handles - 1);
    EXPECT_EQ(specs.chunk_offset(last), specs.regions_size() - (uint64{1} << 19));
    EXPECT_EQ(specs.shadow_offset(last), specs.shadows_size - (uint64{1} << 17));
    EXPECT_EQ(specs.split(last), 15u);
    EXPECT_EQ(specs.first_handle(7, 16), specs.num_handles);
}

TEST(RegionSpecsDeathTest, InvalidLocation) {
    RegionSpecs specs = RegionSpecs::create(make_config(16, 12, 13, 0), no_diagnostics);
    EXPECT_ASSERT(specs.locate(specs.regions_size()), "offset is out of regions");
    EXPECT_ASSERT(specs.locate_handle(0, 16), "handle does not belong to the region");
    EXPECT_ASSERT(specs.locate_handle(1, 15), "handle does not belong to the region");
}
