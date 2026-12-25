#pragma once

#include <charconv>
#include <system_error>

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include "cuw4/base/bits.hpp"
#include "cuw4/base/cancellation.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/sys/huge_pages.hpp"

namespace cuw4 {
    inline bool HugePageSizes::contains(uint64 size_log2) const {
        for (uint64 i = 0; i < count; i++) {
            if (sizes_log2[i] == size_log2) {
                return true;
            }
        }
        return false;
    }

    inline uint64 parse_huge_page_size_log2(std::string_view dir_name) {
        constexpr std::string_view prefix = "hugepages-";
        constexpr std::string_view suffix = "kB";
        if (!dir_name.starts_with(prefix) || !dir_name.ends_with(suffix)) {
            return 0;
        }
        const char* first = dir_name.data() + prefix.size();
        const char* last = dir_name.data() + dir_name.size() - suffix.size();
        uint64 size_kb = 0;
        auto [end, error] = std::from_chars(first, last, size_kb);
        if (error != std::errc{} || end != last || !is_pow2(size_kb)) {
            return 0;
        }
        return intlog2(size_kb) + 10;
    }

    inline HugePageSizes scan_huge_page_sizes(const char* path) {
        CancellationGuard no_cancellation;
        HugePageSizes sizes;
        int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) {
            return sizes;
        }
        // opendir and readdir allocate
        alignas(dirent64) char buffer[1024];
        ssize_t length;
        while ((length = getdents64(fd, buffer, sizeof(buffer))) > 0) {
            for (ssize_t offset = 0; offset < length;) {
                auto* entry = (const dirent64*)advance_ptr(buffer, offset);
                offset += entry->d_reclen;
                uint64 size_log2 = parse_huge_page_size_log2(entry->d_name);
                if (size_log2 && sizes.count < HugePageSizes::capacity) {
                    sizes.sizes_log2[sizes.count++] = size_log2;
                }
            }
        }
        close(fd);
        return sizes;
    }

    inline const HugePageSizes& system_huge_page_sizes() {
        static const HugePageSizes sizes = scan_huge_page_sizes("/sys/kernel/mm/hugepages");
        return sizes;
    }
}
