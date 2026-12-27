#include "cuw4/base/raw_io.hpp"

#include <cerrno>

#include <unistd.h>

#include "cuw4/base/cancellation.hpp"

namespace cuw4 {
    bool write_text(int fd, std::string_view text) {
        CancellationGuard no_cancellation;
        int saved_errno = errno;
        while (!text.empty()) {
            ssize_t result = ::write(fd, text.data(), text.size());
            if (result > 0) {
                text.remove_prefix(result);
            } else if (result == 0 || errno != EINTR) {
                break;
            }
        }
        errno = saved_errno;
        return text.empty();
    }
}
