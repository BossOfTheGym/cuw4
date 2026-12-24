#pragma once

// Runtime options of the allocator. Fields are named after sections and keys of the config file.
//
// Defaults are the initial values of AllocatorOptions, cuw4.conf in the root of the repository repeats them.
// Nothing in the config is fatal, every problem is reported with a warning:
// * a malformed line, an unknown key or a value that cannot be parsed is ignored
// * a section with values that are out of limits or contradict each other falls back to its defaults

#include <string_view>

#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/rca_config.hpp"
#include "cuw4/sys/heap_sharing.hpp"

namespace cuw4 {
    inline constexpr const char* conf_config_variable = "CUW4_CONFIG";

    // [allocator]
    struct CommonOptions {
        HeapSharing heap_sharing{HeapSharing::Private};
        uint64 max_threads{1024};
        uint64 size_cutoff_log2{14};
        uint64 max_alignment_log2{12};
        uint64 max_cached_size_log2{26};
    };

    // [reclaim]
    struct ReclaimOptions {
        uint64 retired_period{64};
        uint64 dead_period{1024};
        uint64 max_arenas_per_reclaim{64};
    };

    // [rca_huge]
    struct HugeRcaOptions {
        bool enabled{false};
        RcaConfig config{
            .region_size_log2 = 36,
            .min_chunk_size_log2 = 30,
            .max_chunk_size_log2 = 30,
            .splits_log2 = 0,
            .page_size_log2 = 30,
            .retain = true,
        };
    };

    struct AllocatorOptions {
        CommonOptions allocator;
        ReclaimOptions reclaim;
        // [rca], the page size is not configurable
        RcaConfig rca{
            .region_size_log2 = 36,
            .min_chunk_size_log2 = 21,
            .max_chunk_size_log2 = 26,
            .splits_log2 = 4,
            .page_size_log2 = 12,
            .retain = false,
        };
        HugeRcaOptions rca_huge;
        // [diagnostics]
        RcaDiagnostics diagnostics{.arena_shadow = false, .shadow_alloc_size_log2 = 6, .chunk_shadow = false};
    };

    // Calls visit(section, key, field) for every key of the config. This is the only list of keys.
    template<class Options, class Visitor>
    void visit_options(Options& options, Visitor&& visit);

    // Replaces every invalid section by its defaults.
    // Afterwards the size cutoff and the maximum alignment do not exceed the smallest chunk of the enabled rcas,
    // so any empty chunk can serve any small allocation and alignment costs nothing at the beginning of a chunk.
    void validate_options(AllocatorOptions& options);

    // The name of the source is used in warnings. The result is valid.
    AllocatorOptions parse_options(std::string_view text, const char* source);

    // Defaults if the path is nullptr or the file cannot be read.
    AllocatorOptions load_options(const char* path);
    AllocatorOptions load_options_from_environment();
}

#include "cuw4/alloc/options.impl.hpp"
