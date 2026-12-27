#pragma once

#include <bit>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/core/alloc_shadow.hpp"
#include "cuw4/core/region_specs.hpp"
#include "cuw4/sys/vmem.hpp"

namespace cuw4 {
    static_assert(conf_max_region_size_log2 - 12 + 1 < 32, "index of a handle must fit into 32 bits");

    inline RegionSpecs RegionSpecs::create(const RcaConfig& config, const RcaDiagnostics& diagnostics) {
        if (CUW4_FAILS(!rca_config_error(config), "invalid config of rca")) {
            return {};
        }

        RegionSpecs specs{
            .num_regions = config.max_chunk_size_log2 - config.min_chunk_size_log2 + 1,
            .region_size_log2 = config.region_size_log2,
            .region_size = intpow2(config.region_size_log2),
            .min_chunk_size_log2 = config.min_chunk_size_log2,
            .splits_log2 = config.splits_log2,
            // shadows are committed separately
            .min_shadow_size_log2 = intlog2(vmem_page_size()),
            .region_cache_size_log2 = config.region_cache_size_log2,
        };
        if (diagnostics.alloc_shadow) {
            specs.shadows_size = specs.shadow_offset({.region = (uint32)specs.num_regions});
        }
        return specs;
    }

    inline uint32 RegionSpecs::find_region(uint64 size) const {
        // logarithm rounded up
        uint64 size_log2 = size > 1 ? std::bit_width(size - 1) : 0;
        uint64 region = size_log2 > min_chunk_size_log2 ? size_log2 - min_chunk_size_log2 : 0;
        return (uint32)(region < num_regions ? region : num_regions);
    }

    inline uint64 RegionSpecs::find_handle(uint64 offset) const {
        CUW4_ASSERT(offset < regions_size(), "offset is out of regions");
        uint64 region = divpow2(offset, region_size_log2);
        // the bit above the offset inside of the region becomes the number of chunks in the region
        uint64 inside = (offset & (region_size - 1)) | region_size;
        return inside >> (min_chunk_size_log2 + region);
    }

    inline ChunkLocation RegionSpecs::locate(uint64 offset) const {
        uint32 handle = (uint32)find_handle(offset);
        uint32 region = (uint32)divpow2(offset, region_size_log2);
        return {region, handle - first_handle(region, 0), handle};
    }

    inline ChunkLocation RegionSpecs::locate_handle(uint32 handle) const {
        CUW4_ASSERT(first_handle((uint32)num_regions - 1, 0) <= handle && handle < num_handles(), "invalid handle");
        uint32 region = (uint32)(num_chunks_log2(0) - intlog2(handle));
        return {region, handle - first_handle(region, 0), handle};
    }

    inline uint64 RegionSpecs::chunk_offset(const ChunkLocation& location) const {
        return mulpow2((uint64)location.region, region_size_log2)
            + mulpow2((uint64)location.chunk, chunk_size_log2(location.region));
    }

    inline uint64 RegionSpecs::shadow_size_log2(uint32 region) const {
        uint64 table_size_log2 = intlog2(alloc_shadow_size(intpow2(chunk_size_log2(region))));
        return table_size_log2 > min_shadow_size_log2 ? table_size_log2 : min_shadow_size_log2;
    }

    inline uint64 RegionSpecs::shadow_offset(const ChunkLocation& location) const {
        // no other region needs more: from one to the next there are two times less chunks, a shadow grows at most two times
        uint64 region_shadows_size_log2 = num_chunks_log2(0) + shadow_size_log2(0);
        return mulpow2((uint64)location.region, region_shadows_size_log2)
            + mulpow2((uint64)location.chunk, shadow_size_log2(location.region));
    }

    inline uint32 RegionSpecs::split(const ChunkLocation& location) const {
        return (uint32)divpow2(location.chunk, num_chunks_log2(location.region) - splits_log2);
    }

    inline uint32 RegionSpecs::num_slots(uint32 region) const {
        if (region_cache_size_log2 < chunk_size_log2(region)) {
            return 0;
        }
        uint64 num_slots_log2 = region_cache_size_log2 - chunk_size_log2(region);
        return uint32{1} << (num_slots_log2 < conf_max_region_slots_log2 ? num_slots_log2 : conf_max_region_slots_log2);
    }

    inline uint32 RegionSpecs::first_handle(uint32 region, uint32 split) const {
        // the number of chunks in the region is the first index, it is as many splits as there are
        return (uint32)mulpow2((uint64)num_splits() + split, num_chunks_log2(region) - splits_log2);
    }
}
