#include "cuw4/base/assert.hpp"

#include <cstdlib>

#include <unistd.h>

#include "cuw4/base/raw_io.hpp"
#include "cuw4/base/raw_message.hpp"

namespace cuw4 {
    namespace {
        // The location goes last: it is the least valuable part if the message is truncated.
        void write_failure(std::string_view kind, SourceLocation location, const char* cond, const char* msg) {
            RawMessage message;
            message.append("cuw4: ").append(kind).append(": ").append(msg);
            if (cond) {
                message.append(", condition: ").append(cond);
            }
            message.append(", at ").append(location.file).append(":").append(location.line).append("\n");
            write_text(STDERR_FILENO, message.text());
        }
    }

    void warn(std::string_view msg) {
        RawMessage message;
        message.append("cuw4: warning: ").append(msg).append("\n");
        write_text(STDERR_FILENO, message.text());
    }

    void abort_(SourceLocation location, const char* msg) {
        write_failure("abort", location, nullptr, msg);
        std::abort();
    }

    void check_failed_(SourceLocation location, const char* cond, const char* msg) {
        write_failure("abort", location, cond, msg);
        std::abort();
    }

    void write_check_failure_(SourceLocation location, const char* cond, const char* msg) {
        write_failure("check failed", location, cond, msg);
    }
}
