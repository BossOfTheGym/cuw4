#pragma once

// Geometry of an rca, pure math: where chunks, their handles and shadows are. Immutable.
//
//     regions   | region 0          | region 1          | ...   region i consists of chunks of size 2^(min_chunk_size_log2 + i)
//               | c c c c c c c c   | c   c   c   c     |
//     handles   | - | region 2 | region 1 | region 0      |   one array for the chunks of all regions, big chunks go first
//
// * All regions have equal size and all sizes are powers of two, so everything is found with shifts, there are no tables.
// * A region of n chunks takes the indexes [n, 2n) in the array of handles. The next region has two times less chunks, so its
//   indexes end where these ones begin: the ranges do not overlap and have no gaps. Indexes below the last region are not used.
//   It is the numeration of nodes of a binary heap, where a region is a level.
// * A region is divided into 2^splits_log2 equal parts of consecutive chunks. Every part has at least one chunk.
// * All offsets are in bytes from the beginning of the corresponding memory.

#include "cuw4/base/bits.hpp"
#include "cuw4/base/conf.hpp"
#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/rca_config.hpp"

namespace cuw4 {
    struct ChunkLocation {
        uint32 region{};
        uint32 chunk{};  // index inside of the region
        uint32 handle{}; // index among all chunks, never zero
    };

    struct RegionSpecs {
        // Falsy result if the config is invalid.
        static RegionSpecs create(const RcaConfig& config, const RcaDiagnostics& diagnostics);

        // Region with the smallest chunks that fit the size, num_regions if there is none.
        uint32 find_region(uint64 size) const;

        // offset is less than regions_size(), it may point inside of a chunk
        ChunkLocation locate(uint64 offset) const;
        ChunkLocation locate_handle(uint32 handle) const;
        // only the handle of the chunk, for the hot path
        uint64 find_handle(uint64 offset) const;

        uint64 chunk_offset(const ChunkLocation& location) const;

        // Allocation shadow of one chunk. Shadows of all regions take equal space, if the smallest chunks have shadows of a page
        // the space of the next regions may be not used completely.
        uint64 shadow_size_log2(uint32 region) const;
        uint64 shadow_offset(const ChunkLocation& location) const;

        // split that the chunk belongs to
        uint32 split(const ChunkLocation& location) const;
        // split == num_splits() gives the end of the last split
        uint32 first_handle(uint32 region, uint32 split) const;

        uint64 chunk_size_log2(uint32 region) const {
            return min_chunk_size_log2 + region;
        }

        // Slots for released chunks that stay ready, see region_pools.hpp. As many as fit the size of the cache, but at most
        // 2^conf_max_region_slots_log2: more of small chunks would only make the search longer.
        uint32 num_slots(uint32 region) const;

        uint64 num_chunks_log2(uint32 region) const {
            return region_size_log2 - chunk_size_log2(region);
        }

        // of all regions, the indexes that are not used are included
        uint64 num_handles() const {
            return 2 * intpow2(num_chunks_log2(0));
        }

        uint32 num_splits() const {
            return uint32{1} << splits_log2;
        }

        uint64 regions_size() const {
            return num_regions << region_size_log2;
        }

        explicit operator bool() const {
            return num_regions;
        }

        // the first four are read on every deallocation
        uint64 num_regions{};
        uint64 region_size_log2{};
        uint64 region_size{};
        uint64 min_chunk_size_log2{};
        uint64 splits_log2{};
        uint64 min_shadow_size_log2{}; // a page
        uint64 shadows_size{};         // of all regions, zero if they are off
        uint64 region_cache_size_log2{};
    };
}

#include "cuw4/core/region_specs.impl.hpp"
