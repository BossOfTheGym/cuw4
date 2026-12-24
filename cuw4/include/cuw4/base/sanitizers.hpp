#pragma once

// Annotations for sanitizers, no-ops if the corresponding sanitizer is disabled.
// gcc defines __SANITIZE_*__, clang provides __has_feature.

#include "cuw4/base/typedefs.hpp"

#if defined(__has_feature)
    #define CUW4_HAS_FEATURE_(feature) __has_feature(feature)
#else
    #define CUW4_HAS_FEATURE_(feature) 0
#endif

#if defined(__SANITIZE_ADDRESS__) || CUW4_HAS_FEATURE_(address_sanitizer)
    #define CUW4_ASAN_ENABLED_ 1
    #include <sanitizer/asan_interface.h>
#else
    #define CUW4_ASAN_ENABLED_ 0
#endif

#if defined(__SANITIZE_THREAD__) || CUW4_HAS_FEATURE_(thread_sanitizer)
    #define CUW4_TSAN_ENABLED_ 1
    #include <sanitizer/tsan_interface.h>
#else
    #define CUW4_TSAN_ENABLED_ 0
#endif

namespace cuw4 {
    inline constexpr bool conf_asan_enabled = CUW4_ASAN_ENABLED_;
    inline constexpr bool conf_tsan_enabled = CUW4_TSAN_ENABLED_;

    // any access to poisoned memory is reported by asan
    inline void poison_memory([[maybe_unused]] void* ptr, [[maybe_unused]] uint64 size) {
#if CUW4_ASAN_ENABLED_
        __asan_poison_memory_region(ptr, size);
#endif
    }

    inline void unpoison_memory([[maybe_unused]] void* ptr, [[maybe_unused]] uint64 size) {
#if CUW4_ASAN_ENABLED_
        __asan_unpoison_memory_region(ptr, size);
#endif
    }

    // tsan_release(ptr) happens before tsan_acquire(ptr) that follows it.
    // For synchronization that tsan cannot see, it does not synchronize anything by itself.
    inline void tsan_acquire([[maybe_unused]] void* ptr) {
#if CUW4_TSAN_ENABLED_
        __tsan_acquire(ptr);
#endif
    }

    inline void tsan_release([[maybe_unused]] void* ptr) {
#if CUW4_TSAN_ENABLED_
        __tsan_release(ptr);
#endif
    }
}
