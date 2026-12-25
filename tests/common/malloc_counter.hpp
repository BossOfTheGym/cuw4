#pragma once

// Counts calls of malloc, free and the like made by the current thread, those made inside of libc included.
// Must be included by one source file of the executable: it replaces the functions. Under sanitizers it uses their hooks.

#include <cerrno>
#include <cstddef>

#include "cuw4/base/sanitizers.hpp"
#include "cuw4/base/typedefs.hpp"

constinit thread_local cuw4::uint64 num_malloc_calls = 0;

#if CUW4_ASAN_ENABLED_ || CUW4_TSAN_ENABLED_

// gcc does not install sanitizer/allocator_interface.h
extern "C" int __sanitizer_install_malloc_and_free_hooks(
    void (*malloc_hook)(const volatile void*, size_t), void (*free_hook)(const volatile void*)
);

[[maybe_unused]] static const int malloc_hooks_installed = __sanitizer_install_malloc_and_free_hooks(
    [](const volatile void*, size_t) { num_malloc_calls++; },
    [](const volatile void*) { num_malloc_calls++; }
);

#else

// libraries must see these functions
#pragma GCC visibility push(default)

extern "C" {
    void* __libc_malloc(size_t size);
    void* __libc_calloc(size_t count, size_t size);
    void* __libc_realloc(void* ptr, size_t size);
    void* __libc_memalign(size_t alignment, size_t size);
    void __libc_free(void* ptr);

    void* malloc(size_t size) {
        num_malloc_calls++;
        return __libc_malloc(size);
    }

    void* calloc(size_t count, size_t size) {
        num_malloc_calls++;
        return __libc_calloc(count, size);
    }

    void* realloc(void* ptr, size_t size) {
        num_malloc_calls++;
        return __libc_realloc(ptr, size);
    }

    void* memalign(size_t alignment, size_t size) {
        num_malloc_calls++;
        return __libc_memalign(alignment, size);
    }

    void* aligned_alloc(size_t alignment, size_t size) {
        return memalign(alignment, size);
    }

    int posix_memalign(void** ptr, size_t alignment, size_t size) {
        *ptr = memalign(alignment, size);
        return *ptr ? 0 : ENOMEM;
    }

    void free(void* ptr) {
        num_malloc_calls++;
        __libc_free(ptr);
    }
}

#pragma GCC visibility pop

#endif
