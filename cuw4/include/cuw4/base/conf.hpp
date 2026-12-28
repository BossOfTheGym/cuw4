#pragma once

// Compile-time constants. Everything that can be changed at runtime belongs to AllocatorOptions, only its defaults are here.
// Values that come from config.hpp are set when the library is built, see build_config.cmake.

#include <string_view>

#include "cuw4/base/config.hpp"
#include "cuw4/base/typedefs.hpp"

// value of a macro as a string literal
#define CUW4_TEXT(macro) CUW4_TEXT_(macro)
#define CUW4_TEXT_(value) #value

namespace cuw4 {
    inline constexpr bool conf_checks_enabled = CUW4_ENABLE_CHECKS;

    inline constexpr uint64 conf_cacheline = 64;
    // Cpus prefetch lines in pairs. Data that different threads write at the same time should not be in one pair.
    inline constexpr uint64 conf_cacheline_pair = 2 * conf_cacheline;

    inline constexpr uint64 conf_min_alloc_size = 32;
    inline constexpr uint64 conf_min_alignment = 32;

    // chunk handles are cells of this size, a handle has the same index as its chunk
    inline constexpr uint64 conf_handle_size = 192;
    static_assert(conf_handle_size % conf_cacheline == 0);

    // of a segment of a pool, see segment_chunk_pool.hpp
#ifdef CUW4_EXP_BITS
    inline constexpr uint64 conf_segment_handle_size = 384;
#else
    inline constexpr uint64 conf_segment_handle_size = 2 * conf_cacheline_pair;
#endif

    // low bits of a pointer to a chunk owner are used to store data
    inline constexpr uint64 conf_owner_alignment = 64;

    // rca: one region per chunk size, a region is divided into splits to reduce contention
    inline constexpr uint64 conf_max_regions = 8;
    inline constexpr uint64 conf_max_splits_log2 = 4;
    // the most chunks that a region keeps ready in slots, see region_cache_size_log2
    inline constexpr uint64 conf_max_region_slots_log2 = 2;
    inline constexpr uint64 conf_max_chunk_size_log2 = 30;

    // Tunable constants.

    // name of the environment variable with the path to the config file
    inline constexpr const char* conf_config_variable = CUW4_CONFIG_VARIABLE;

    // An empty chunk of the smallest allowed size serves any request with the default cutoff and alignment, so the defaults of
    // [allocator] fit any valid rca, see options.impl.hpp.
    inline constexpr uint64 conf_min_chunk_size_log2 = CUW4_MIN_CHUNK_SIZE_LOG2;
    static_assert(
        conf_min_chunk_size_log2 >= 14,
        "CUW4_MIN_CHUNK_SIZE_LOG2 is less than 14, such chunks cannot be used: the greatest ones have at least 2 MiB and there are "
        "at most 8 sizes"
    );
    static_assert(conf_min_chunk_size_log2 <= conf_max_chunk_size_log2, "CUW4_MIN_CHUNK_SIZE_LOG2 is greater than 30");

    // all regions of two rcas take at most a half of the 47-bit user address space
    inline constexpr uint64 conf_max_region_size_log2 = CUW4_MAX_REGION_SIZE_LOG2;
    static_assert(
        conf_max_region_size_log2 <= 46 && 2 * conf_max_regions <= uint64{1} << (46 - conf_max_region_size_log2),
        "CUW4_MAX_REGION_SIZE_LOG2 is greater than 42"
    );

    // ArenaList: spare arenas tried per request
    inline constexpr uint64 conf_arena_list_probes = CUW4_ARENA_LIST_PROBES;
    static_assert(conf_arena_list_probes > 0, "CUW4_ARENA_LIST_PROBES is zero, spare arenas would never be used");

    // a new chunk is not greater than this part of the memory of its category, unless the request demands it
    inline constexpr uint64 conf_chunk_share_log2 = CUW4_CHUNK_SHARE_LOG2;
    static_assert(conf_chunk_share_log2 < 64, "CUW4_CHUNK_SHARE_LOG2 is greater than 63");

    // Graveyard: places for single elements, the rest goes to lists
    inline constexpr uint32 conf_graveyard_slots = CUW4_GRAVEYARD_SLOTS;
    static_assert(
        0 < CUW4_GRAVEYARD_SLOTS && CUW4_GRAVEYARD_SLOTS <= 4096, "CUW4_GRAVEYARD_SLOTS is not in [1, 4096]"
    );

    // Defaults of AllocatorOptions, conf_default_<section>_<key>. Limits are checked in options.impl.hpp by the same functions that check
    // the config file.

    inline constexpr std::string_view conf_default_allocator_heap_sharing = CUW4_ALLOCATOR_HEAP_SHARING;
    static_assert(
        conf_default_allocator_heap_sharing == "private" || conf_default_allocator_heap_sharing == "shared",
        "CUW4_ALLOCATOR_HEAP_SHARING is neither private nor shared"
    );
    inline constexpr uint64 conf_default_allocator_max_threads = CUW4_ALLOCATOR_MAX_THREADS;
    inline constexpr uint64 conf_default_allocator_size_cutoff_log2 = CUW4_ALLOCATOR_SIZE_CUTOFF_LOG2;
    inline constexpr uint64 conf_default_allocator_max_alignment_log2 = CUW4_ALLOCATOR_MAX_ALIGNMENT_LOG2;
    inline constexpr uint64 conf_default_allocator_cache_size_log2 = CUW4_ALLOCATOR_CACHE_SIZE_LOG2;
    inline constexpr uint64 conf_default_allocator_max_cached_chunk_size_log2 = CUW4_ALLOCATOR_MAX_CACHED_CHUNK_SIZE_LOG2;

    inline constexpr uint64 conf_default_reclaim_retired_period = CUW4_RECLAIM_RETIRED_PERIOD;
    inline constexpr uint64 conf_default_reclaim_dead_period = CUW4_RECLAIM_DEAD_PERIOD;
    inline constexpr uint64 conf_default_reclaim_max_arenas_per_reclaim = CUW4_RECLAIM_MAX_ARENAS_PER_RECLAIM;

    inline constexpr uint64 conf_default_rca_region_size_log2 = CUW4_RCA_REGION_SIZE_LOG2;
    inline constexpr uint64 conf_default_rca_min_chunk_size_log2 = CUW4_RCA_MIN_CHUNK_SIZE_LOG2;
    inline constexpr uint64 conf_default_rca_max_chunk_size_log2 = CUW4_RCA_MAX_CHUNK_SIZE_LOG2;
    inline constexpr uint64 conf_default_rca_splits_log2 = CUW4_RCA_SPLITS_LOG2;
    inline constexpr bool conf_default_rca_retain = CUW4_RCA_RETAIN;
    inline constexpr uint64 conf_default_rca_region_cache_size_log2 = CUW4_RCA_REGION_CACHE_SIZE_LOG2;

    inline constexpr bool conf_default_rca_huge_enabled = CUW4_RCA_HUGE_ENABLED;
    inline constexpr uint64 conf_default_rca_huge_page_size_log2 = CUW4_RCA_HUGE_PAGE_SIZE_LOG2;
    inline constexpr uint64 conf_default_rca_huge_region_size_log2 = CUW4_RCA_HUGE_REGION_SIZE_LOG2;
    inline constexpr uint64 conf_default_rca_huge_min_chunk_size_log2 = CUW4_RCA_HUGE_MIN_CHUNK_SIZE_LOG2;
    inline constexpr uint64 conf_default_rca_huge_max_chunk_size_log2 = CUW4_RCA_HUGE_MAX_CHUNK_SIZE_LOG2;
    inline constexpr uint64 conf_default_rca_huge_splits_log2 = CUW4_RCA_HUGE_SPLITS_LOG2;
    inline constexpr bool conf_default_rca_huge_retain = CUW4_RCA_HUGE_RETAIN;

    inline constexpr uint64 conf_default_pool_max_size_log2 = CUW4_POOL_MAX_SIZE_LOG2;
    inline constexpr uint64 conf_default_pool_segment_size_log2 = CUW4_POOL_SEGMENT_SIZE_LOG2;

    inline constexpr uint64 conf_default_segment_arena_max_size_log2 = CUW4_SEGMENT_ARENA_MAX_SIZE_LOG2;
    inline constexpr uint64 conf_default_segment_arena_segment_size_log2 = CUW4_SEGMENT_ARENA_SEGMENT_SIZE_LOG2;

    inline constexpr bool conf_default_diagnostics_alloc_shadow = CUW4_DIAGNOSTICS_ALLOC_SHADOW;
    inline constexpr bool conf_default_diagnostics_chunk_shadow = CUW4_DIAGNOSTICS_CHUNK_SHADOW;
}
