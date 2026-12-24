#pragma once

#include "cuw4/base/conf.hpp"
#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    // all regions of two rcas take at most a half of the 47-bit user address space
    inline constexpr uint64 conf_max_region_size_log2 = 42;
    static_assert(2 * conf_max_regions <= uint64{1} << (46 - conf_max_region_size_log2));

    // There is one region per chunk size, chunk sizes are all powers of two from min to max.
    struct RcaConfig {
        uint64 region_size_log2{};
        uint64 min_chunk_size_log2{};
        uint64 max_chunk_size_log2{};
        uint64 splits_log2{};
        uint64 page_size_log2{}; // 12: regular, 21: transparent huge pages, other: hugetlb
        bool retain{};           // released chunks stay committed
    };

    struct RcaDiagnostics {
        bool arena_shadow{};
        uint64 shadow_alloc_size_log2{}; // assumed size of an allocation, defines the number of records
        bool chunk_shadow{};
    };

    // Returns the reason why the config is invalid, nullptr if it is valid.
    inline const char* rca_config_error(const RcaConfig& config) {
        // sums below do not overflow: values are bounded by the checks above them
        if (config.max_chunk_size_log2 > conf_max_chunk_size_log2) {
            return "max_chunk_size_log2 is greater than 30";
        }
        if (config.min_chunk_size_log2 > config.max_chunk_size_log2) {
            return "min_chunk_size_log2 is greater than max_chunk_size_log2";
        }
        if (config.max_chunk_size_log2 - config.min_chunk_size_log2 >= conf_max_regions) {
            return "there are more than 8 chunk sizes";
        }
        if (config.page_size_log2 < 12) {
            return "page_size_log2 is less than 12";
        }
        if (config.page_size_log2 > config.min_chunk_size_log2) {
            return "page_size_log2 is greater than min_chunk_size_log2";
        }
        if (config.splits_log2 > conf_max_splits_log2) {
            return "splits_log2 is greater than 4";
        }
        if (config.region_size_log2 > conf_max_region_size_log2) {
            return "region_size_log2 is greater than 42";
        }
        if (config.region_size_log2 < config.max_chunk_size_log2 + config.splits_log2) {
            return "region_size_log2 is less than max_chunk_size_log2 + splits_log2, some splits have no chunks";
        }
        return nullptr;
    }

    // numbers in the messages above
    static_assert(conf_max_chunk_size_log2 == 30 && conf_max_regions == 8 && conf_max_splits_log2 == 4);
}
