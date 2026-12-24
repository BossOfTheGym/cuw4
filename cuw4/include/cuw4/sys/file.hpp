#pragma once

// Reading of whole files with system calls only.

#include <string_view>

#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    // Owns a private mapping, release() must be called. An empty file is a valid content.
    struct FileContent {
        std::string_view text() const;
        void release();

        explicit operator bool() const {
            return data;
        }

        char* data{};
        uint64 size{};
        uint64 mapped_size{};
    };

    // Reads a regular file up to the size it has when it is opened. On failure returns empty content and sets errno.
    FileContent read_file(const char* path);
}

#include "cuw4/sys/file.impl.hpp"
