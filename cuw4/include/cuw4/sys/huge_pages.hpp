#pragma once

// Sizes of explicit huge pages (hugetlb) supported by the system. A supported size does not mean that there are free pages.

#include <string_view>

#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    struct HugePageSizes {
        static constexpr uint64 capacity = 8;

        bool contains(uint64 size_log2) const;

        uint64 sizes_log2[capacity]{}; // in no particular order
        uint64 count{};
    };

    // The directory is scanned once.
    const HugePageSizes& system_huge_page_sizes();

    // Scans a directory with the structure of /sys/kernel/mm/hugepages. No sizes if it cannot be read.
    HugePageSizes scan_huge_page_sizes(const char* path);

    // "hugepages-2048kB" -> 21, zero if the name has another format
    uint64 parse_huge_page_size_log2(std::string_view dir_name);
}

#include "cuw4/sys/huge_pages.impl.hpp"
