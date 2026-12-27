#include "cuw4/sys/file.hpp"

#include <algorithm>
#include <cerrno>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cuw4/base/cancellation.hpp"
#include "cuw4/base/ptr.hpp"

namespace cuw4 {
    std::string_view FileContent::text() const {
        return {(const char*)memory.ptr, size};
    }

    void FileContent::release() {
        if (memory) {
            vmem_release(memory);
        }
        *this = {};
    }

    namespace {
        FileContent read_descriptor(int fd) {
            struct stat info;
            if (::fstat(fd, &info) != 0) {
                return {};
            }
            if (!S_ISREG(info.st_mode)) {
                errno = EINVAL;
                return {};
            }

            // an empty range cannot be reserved
            FileContent content{.memory = vmem_reserve(std::max<uint64>(info.st_size, 1), 1, HeapSharing::Private)};
            if (!content) {
                return {};
            }
            auto fail = [&]() -> FileContent {
                int error = errno;
                content.release();
                errno = error;
                return {};
            };
            if (!vmem_commit(content.memory.ptr, content.memory.size, HeapSharing::Private)) {
                return fail();
            }
            while (content.size < (uint64)info.st_size) {
                ssize_t result = ::read(fd, advance_ptr(content.memory.ptr, content.size), info.st_size - content.size);
                if (result > 0) {
                    content.size += result;
                } else if (result == 0) {
                    break; // the file has been truncated
                } else if (errno != EINTR) {
                    return fail();
                }
            }
            return content;
        }
    }

    FileContent read_file(const char* path) {
        CancellationGuard no_cancellation;
        int fd = -1;
        do {
            // O_NONBLOCK: open must not wait for a writer if the path is a pipe
            fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        } while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            return {};
        }

        FileContent content = read_descriptor(fd);
        int read_errno = errno;
        ::close(fd);
        errno = read_errno;
        return content;
    }
}
