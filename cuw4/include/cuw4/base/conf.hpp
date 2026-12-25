#pragma once

// Compile-time constants. Everything that can be changed at runtime belongs to AllocatorOptions.

#include "cuw4/base/config.hpp"
#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    inline constexpr bool conf_checks_enabled = CUW4_ENABLE_CHECKS;

    inline constexpr uint64 conf_cacheline = 64;

    inline constexpr uint64 conf_min_alloc_size = 16;
    inline constexpr uint64 conf_min_alignment = 16;

    // chunk handles are cells of this size, a handle has the same index as its chunk
    inline constexpr uint64 conf_handle_size = 128;
    static_assert(conf_handle_size % conf_cacheline == 0);

    // low bits of a pointer to a chunk owner are used to store data
    inline constexpr uint64 conf_owner_alignment = 64;

    // rca: one region per chunk size, a region is divided into splits to reduce contention
    inline constexpr uint64 conf_max_regions = 8;
    inline constexpr uint64 conf_max_splits_log2 = 4;
    inline constexpr uint64 conf_max_chunk_size_log2 = 30;

    // Powers of two from conf_min_alignment to the biggest chunk. The options decide how many of them are used.
    inline constexpr uint64 conf_max_alignments = 27;
    static_assert(conf_min_alignment << (conf_max_alignments - 1) == uint64{1} << conf_max_chunk_size_log2);
}
