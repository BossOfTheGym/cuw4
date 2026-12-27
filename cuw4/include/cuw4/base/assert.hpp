#pragma once

// Checks. The control flow around them never depends on the build:
// * CUW4_CHECK(cond, msg)  critical check, always enabled, aborts.
// * CUW4_ABORT(msg)        always enabled, aborts.
// * CUW4_ASSERT(cond, msg) aborts. When the checks are disabled the condition is compiled but not evaluated.
// * CUW4_FAILS(cond, msg)  expression equal to !(cond), always evaluated. Reports the failure if the checks are enabled:
//                          if (CUW4_FAILS(memory.fits<T>(), "invalid memory")) { return {}; }
//
// Messages are string literals. Nothing here allocates.

#include <string_view>

#include "cuw4/base/conf.hpp"

namespace cuw4 {
    [[gnu::cold]] void warn(std::string_view msg);

    struct SourceLocation {
        const char* file{};
        uint64 line{};
    };

    [[noreturn, gnu::cold]] void abort_(SourceLocation location, const char* msg);
    [[noreturn, gnu::cold]] void check_failed_(SourceLocation location, const char* cond, const char* msg);
    [[gnu::cold]] void write_check_failure_(SourceLocation location, const char* cond, const char* msg);

    // Always returns true. Inline: the compiler sees it, so the result is not tested and nothing is left if the checks are disabled.
    inline bool report_failure_(SourceLocation location, const char* cond, const char* msg) {
        if (conf_checks_enabled) {
            write_check_failure_(location, cond, msg);
        }
        return true;
    }
}

#define CUW4_SOURCE_LOCATION_ (::cuw4::SourceLocation{__FILE__, __LINE__})

#define CUW4_ABORT(msg) ::cuw4::abort_(CUW4_SOURCE_LOCATION_, msg)

#define CUW4_CHECK(cond, msg) \
    do { \
        if (!(cond)) [[unlikely]] { \
            ::cuw4::check_failed_(CUW4_SOURCE_LOCATION_, #cond, msg); \
        } \
    } while (0)

#define CUW4_ASSERT(cond, msg) \
    do { \
        if (::cuw4::conf_checks_enabled && !(cond)) [[unlikely]] { \
            ::cuw4::check_failed_(CUW4_SOURCE_LOCATION_, #cond, msg); \
        } \
    } while (0)

// For functions that a hot path calls now and then. clang: they are not inlined and preserve registers themselves, so the hot path has nothing
// to save at its beginning. gcc does not need it, it saves registers only where it leaves the hot path.
#ifdef __clang__
    #define CUW4_RARE_CALL [[clang::preserve_most, clang::noinline]]
#else
    #define CUW4_RARE_CALL
#endif

#define CUW4_FAILS(cond, msg) (!(cond) && ::cuw4::report_failure_(CUW4_SOURCE_LOCATION_, #cond, msg))
