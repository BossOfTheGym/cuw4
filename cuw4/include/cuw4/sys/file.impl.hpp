#pragma once

#include <algorithm>
#include <cerrno>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cuw4/base/cancellation.hpp"
#include "cuw4/sys/file.hpp"

namespace cuw4 {
    inline std::string_view FileContent::text() const {
        return {data, size};
    }

    inline void FileContent::release() {
        if (data) {
            ::munmap(data, mapped_size);
        }
        *this = {};
    }

    inline FileContent read_descriptor_(int fd) {
        struct stat info;
        if (::fstat(fd, &info) != 0) {
            return {};
        }
        if (!S_ISREG(info.st_mode)) {
            errno = EINVAL;
            return {};
        }

        // an empty mapping is an error
        uint64 mapped_size = std::max<uint64>(info.st_size, 1);
        void* memory = ::mmap(nullptr, mapped_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory == MAP_FAILED) {
            return {};
        }

        FileContent content{(char*)memory, 0, mapped_size};
        while (content.size < (uint64)info.st_size) {
            ssize_t result = ::read(fd, content.data + content.size, info.st_size - content.size);
            if (result > 0) {
                content.size += result;
            } else if (result == 0) {
                break; // the file has been truncated
            } else if (errno != EINTR) {
                int read_errno = errno;
                content.release();
                errno = read_errno;
                return {};
            }
        }
        return content;
    }

    inline FileContent read_file(const char* path) {
        CancellationGuard no_cancellation;
        int fd = -1;
        do {
            // O_NONBLOCK: open must not wait for a writer if the path is a pipe
            fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        } while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            return {};
        }

        FileContent content = read_descriptor_(fd);
        int read_errno = errno;
        ::close(fd);
        errno = read_errno;
        return content;
    }
}
