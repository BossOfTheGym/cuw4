#pragma once

// Runtime options of the allocator. Fields are named after sections and keys of the config file.
//
// Defaults are the initial values of AllocatorOptions. They are set when the library is built, cuw4.conf in the root of the repository
// has the standard ones.
// Nothing in the config is fatal, every problem is reported with a warning:
// * a malformed line, an unknown key or a value that cannot be parsed is ignored
// * a section with values that are out of limits or contradict each other falls back to its defaults
// * pools are turned off if [pool] is invalid and its defaults do not fit the other sections either, the same with [segment_arena]

#include <string_view>

#include "cuw4/base/conf.hpp"
#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/arena_segments.hpp"
#include "cuw4/core/pool_size.hpp"
#include "cuw4/core/rca_config.hpp"
#include "cuw4/sys/heap_sharing.hpp"

namespace cuw4 {
    // [allocator]
    struct CommonOptions {
        HeapSharing heap_sharing{
            conf_default_allocator_heap_sharing == "shared" ? HeapSharing::Shared : HeapSharing::Private
        };
        uint64 max_threads{conf_default_allocator_max_threads};
        uint64 size_cutoff_log2{conf_default_allocator_size_cutoff_log2};
        uint64 max_alignment_log2{conf_default_allocator_max_alignment_log2};
        uint64 cache_size_log2{conf_default_allocator_cache_size_log2};
        uint64 max_cached_chunk_size_log2{conf_default_allocator_max_cached_chunk_size_log2};
    };

    // [reclaim]
    struct ReclaimOptions {
        uint64 retired_period{conf_default_reclaim_retired_period};
        uint64 dead_period{conf_default_reclaim_dead_period};
        uint64 max_arenas_per_reclaim{conf_default_reclaim_max_arenas_per_reclaim};
    };

    // [rca_huge]
    struct HugeRcaOptions {
        bool enabled{conf_default_rca_huge_enabled};
        RcaConfig config{
            .region_size_log2 = conf_default_rca_huge_region_size_log2,
            .min_chunk_size_log2 = conf_default_rca_huge_min_chunk_size_log2,
            .max_chunk_size_log2 = conf_default_rca_huge_max_chunk_size_log2,
            .splits_log2 = conf_default_rca_huge_splits_log2,
            .page_size_log2 = conf_default_rca_huge_page_size_log2,
            .retain = conf_default_rca_huge_retain,
        };
    };

    struct AllocatorOptions {
        CommonOptions allocator;
        ReclaimOptions reclaim;
        // [rca], the page size is not configurable. Regions of [rca_huge] have no cache, its chunks are retained by default.
        RcaConfig rca{
            .region_size_log2 = conf_default_rca_region_size_log2,
            .min_chunk_size_log2 = conf_default_rca_min_chunk_size_log2,
            .max_chunk_size_log2 = conf_default_rca_max_chunk_size_log2,
            .splits_log2 = conf_default_rca_splits_log2,
            .page_size_log2 = 12,
            .retain = conf_default_rca_retain,
            .region_cache_size_log2 = conf_default_rca_region_cache_size_log2,
        };
        HugeRcaOptions rca_huge;
        PoolConfig pool{
            .max_size_log2 = conf_default_pool_max_size_log2,
            .segment_size_log2 = conf_default_pool_segment_size_log2,
        };
        SegmentArenaConfig segment_arena{
            .max_size_log2 = conf_default_segment_arena_max_size_log2,
            .segment_size_log2 = conf_default_segment_arena_segment_size_log2,
        };
        // [diagnostics]
        RcaDiagnostics diagnostics{
            .alloc_shadow = conf_default_diagnostics_alloc_shadow,
            .chunk_shadow = conf_default_diagnostics_chunk_shadow,
        };
    };

    // Calls visit(section, key, field) for every key of the config. This is the only list of keys.
    template<class Options, class Visitor>
    void visit_options(Options& options, Visitor&& visit);

    // Replaces every invalid section by its defaults.
    // Afterwards the size cutoff and the maximum alignment do not exceed the smallest chunk of the enabled rcas,
    // so any empty chunk can serve any small allocation and alignment costs nothing at the beginning of a chunk.
    // Segments are not less than the maximum alignment, every chunk of [rca] has a segment for every size of pools and at least one arena.
    void validate_options(AllocatorOptions& options);

    // The name of the source is used in warnings. The result is valid.
    AllocatorOptions parse_options(std::string_view text, const char* source);

    // Defaults if the path is nullptr or the file cannot be read.
    AllocatorOptions load_options(const char* path);
    AllocatorOptions load_options_from_environment();
}

#include "cuw4/alloc/options.impl.hpp"
