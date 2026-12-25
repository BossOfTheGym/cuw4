#pragma once

// Geometry of an rca, pure math: where chunks, their handles and shadows are. Immutable.
//
//     regions   | region 0          | region 1          | ...   region i consists of chunks of size 2^(min_chunk_size_log2 + i)
//               | c c c c c c c c   | c   c   c   c     |
//     handles   | h h h h h h h h h h h h ...                 one index for the chunks of all regions, in the same order
//
// * All regions have equal size and all sizes are powers of two, so everything is found with shifts.
// * A region is divided into 2^splits_log2 equal parts of consecutive chunks. Every part has at least one chunk.
// * All offsets are in bytes from the beginning of the corresponding memory.

#include "cuw4/base/conf.hpp"
#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/rca_config.hpp"

namespace cuw4 {
    struct ChunkLocation {
        uint32 region{};
        uint32 chunk{};  // index inside of the region
        uint32 handle{}; // index among all chunks
    };

    struct RegionSpec {
        uint32 first_handle{};
        uint32 shadow_size_log2{}; // allocation shadow of one chunk, zero if it is off
        uint64 shadow_offset{};    // shadow of the first chunk
    };

    struct RegionSpecs {
        // Falsy result if the config is invalid.
        static RegionSpecs create(const RcaConfig& config, const RcaDiagnostics& diagnostics);

        // Region with the smallest chunks that fit the size, num_regions if there is none.
        uint32 find_region(uint64 size) const;

        // offset is less than regions_size(), it may point inside of a chunk
        ChunkLocation locate(uint64 offset) const;
        ChunkLocation locate_handle(uint32 region, uint32 handle) const;

        uint64 chunk_offset(const ChunkLocation& location) const;
        uint64 shadow_offset(const ChunkLocation& location) const;

        // split that the chunk belongs to
        uint32 split(const ChunkLocation& location) const;
        // split == num_splits() gives the end of the last split
        uint32 first_handle(uint32 region, uint32 split) const;

        uint64 chunk_size_log2(uint32 region) const {
            return min_chunk_size_log2 + region;
        }

        uint64 num_chunks_log2(uint32 region) const {
            return region_size_log2 - chunk_size_log2(region);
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

        uint64 num_regions{};
        uint64 region_size_log2{};
        uint64 min_chunk_size_log2{};
        uint64 splits_log2{};
        uint64 num_handles{};
        uint64 shadows_size{};
        RegionSpec regions[conf_max_regions]{};
    };
}

#include "cuw4/core/region_specs.impl.hpp"
