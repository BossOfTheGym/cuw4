#pragma once

#include <bit>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/core/arena_shadow.hpp"
#include "cuw4/core/region_specs.hpp"
#include "cuw4/sys/vmem.hpp"

namespace cuw4 {
    // sum over all regions, the biggest one has the smallest chunks and every next one has two times less of them
    static_assert(conf_max_region_size_log2 - 12 + 1 < 32, "index of a handle must fit into 32 bits");

    inline RegionSpecs RegionSpecs::create(const RcaConfig& config, const RcaDiagnostics& diagnostics) {
        if (CUW4_FAILS(!rca_config_error(config), "invalid config of rca")) {
            return {};
        }
        uint64 alloc_size_log2 = diagnostics.shadow_alloc_size_log2;
        if (CUW4_FAILS(
                !diagnostics.arena_shadow
                    || (intlog2(conf_min_alloc_size) <= alloc_size_log2 && alloc_size_log2 <= conf_max_chunk_size_log2),
                "invalid shadow_alloc_size_log2"
            )) {
            return {};
        }

        RegionSpecs specs{
            .num_regions = config.max_chunk_size_log2 - config.min_chunk_size_log2 + 1,
            .region_size_log2 = config.region_size_log2,
            .min_chunk_size_log2 = config.min_chunk_size_log2,
            .splits_log2 = config.splits_log2,
        };
        constexpr uint64 record_size_log2 = intlog2(sizeof(ArenaShadowEntry));
        uint64 page_size_log2 = intlog2(vmem_page_size());
        for (uint32 region = 0; region < specs.num_regions; region++) {
            RegionSpec& spec = specs.regions[region];
            uint64 num_chunks = intpow2(specs.num_chunks_log2(region));
            spec.first_handle = (uint32)specs.num_handles;
            spec.shadow_offset = specs.shadows_size;
            specs.num_handles += num_chunks;
            if (diagnostics.arena_shadow) {
                // a record per assumed allocation, but at least a page: shadows are committed separately
                uint64 records_size_log2 = specs.chunk_size_log2(region) + record_size_log2;
                spec.shadow_size_log2 = (uint32)(records_size_log2 > page_size_log2 + alloc_size_log2
                    ? records_size_log2 - alloc_size_log2
                    : page_size_log2);
                specs.shadows_size += mulpow2(num_chunks, spec.shadow_size_log2);
            }
        }
        return specs;
    }

    inline uint32 RegionSpecs::find_region(uint64 size) const {
        // logarithm rounded up
        uint64 size_log2 = size > 1 ? std::bit_width(size - 1) : 0;
        uint64 region = size_log2 > min_chunk_size_log2 ? size_log2 - min_chunk_size_log2 : 0;
        return (uint32)(region < num_regions ? region : num_regions);
    }

    inline ChunkLocation RegionSpecs::locate(uint64 offset) const {
        CUW4_ASSERT(offset < regions_size(), "offset is out of regions");
        uint32 region = (uint32)divpow2(offset, region_size_log2);
        uint32 chunk = (uint32)divpow2(modpow2(offset, region_size_log2), chunk_size_log2(region));
        return {region, chunk, regions[region].first_handle + chunk};
    }

    inline ChunkLocation RegionSpecs::locate_handle(uint32 region, uint32 handle) const {
        uint32 chunk = handle - regions[region].first_handle;
        CUW4_ASSERT(region < num_regions && chunk < intpow2(num_chunks_log2(region)), "handle does not belong to the region");
        return {region, chunk, handle};
    }

    inline uint64 RegionSpecs::chunk_offset(const ChunkLocation& location) const {
        return mulpow2((uint64)location.region, region_size_log2)
            + mulpow2((uint64)location.chunk, chunk_size_log2(location.region));
    }

    inline uint64 RegionSpecs::shadow_offset(const ChunkLocation& location) const {
        const RegionSpec& spec = regions[location.region];
        return spec.shadow_offset + mulpow2((uint64)location.chunk, spec.shadow_size_log2);
    }

    inline uint32 RegionSpecs::split(const ChunkLocation& location) const {
        return (uint32)divpow2(location.chunk, num_chunks_log2(location.region) - splits_log2);
    }

    inline uint32 RegionSpecs::first_handle(uint32 region, uint32 split) const {
        return regions[region].first_handle + (uint32)mulpow2((uint64)split, num_chunks_log2(region) - splits_log2);
    }
}
