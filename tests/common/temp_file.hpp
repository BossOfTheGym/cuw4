#pragma once

#include <stdexcept>
#include <string>
#include <string_view>

#include <gtest/gtest.h>
#include <stdlib.h>
#include <unistd.h>

// File with the given content, removed by the destructor.
struct TempFile {
    explicit TempFile(std::string_view content) : path{testing::TempDir() + "cuw4_test_XXXXXX"} {
        int fd = ::mkstemp(path.data());
        bool written = fd >= 0 && ::write(fd, content.data(), content.size()) == (ssize_t)content.size();
        ::close(fd);
        if (!written) {
            throw std::runtime_error{"cannot create a temporary file"};
        }
    }

    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;

    ~TempFile() {
        ::unlink(path.c_str());
    }

    std::string path;
};
