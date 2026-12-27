#pragma once

// Output with system calls only.

#include <string_view>

namespace cuw4 {
    // Preserves errno. Returns false if the text was not written completely. Not a cancellation point.
    bool write_text(int fd, std::string_view text);
}
