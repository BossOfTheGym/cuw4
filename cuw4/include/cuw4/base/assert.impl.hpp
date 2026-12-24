#pragma once

#include <cstdlib>

#include <unistd.h>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/raw_io.hpp"

namespace cuw4 {
    [[gnu::cold, gnu::noinline]] inline void warn(std::string_view msg) {
        RawMessage message;
        message.append("cuw4: warning: ").append(msg).append("\n");
        message.write_to(STDERR_FILENO);
    }

    // The location goes last: it is the least valuable part if the message is truncated.
    [[gnu::cold, gnu::noinline]] inline void write_failure_(
        std::string_view kind, SourceLocation location, const char* cond, const char* msg
    ) {
        RawMessage message;
        message.append("cuw4: ").append(kind).append(": ").append(msg);
        if (cond) {
            message.append(", condition: ").append(cond);
        }
        message.append(", at ").append(location.file).append(":").append(location.line).append("\n");
        message.write_to(STDERR_FILENO);
    }

    [[gnu::cold, gnu::noinline]] inline void abort_(SourceLocation location, const char* msg) {
        write_failure_("abort", location, nullptr, msg);
        std::abort();
    }

    [[gnu::cold, gnu::noinline]] inline void check_failed_(SourceLocation location, const char* cond, const char* msg) {
        write_failure_("abort", location, cond, msg);
        std::abort();
    }

    inline bool report_failure_(SourceLocation location, const char* cond, const char* msg) {
        if (conf_checks_enabled) {
            write_failure_("check failed", location, cond, msg);
        }
        return true;
    }
}
