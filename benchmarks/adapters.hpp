#pragma once

// Allocators behind a common interface.
//
// * Every library is loaded with dlopen, a call goes through the same two pointers for all of them: to the adapter and from the adapter
//   to the library. So nobody gains from inlining and symbols of the libraries do not replace malloc of the program.
// * An adapter calls what a program written for this allocator would call: size and alignment are passed to free if the allocator
//   accepts them, the aligned function is called only if malloc does not guarantee the alignment.

#include <cstdint>

namespace bench {
    // What the program knows about its data. Used only by allocators that can make something of it.
    enum class Lifetime : uint32_t { Unknown, Short, Long };
    inline constexpr uint32_t num_lifetimes = 3;

    struct Adapter {
        void* (*allocate[num_lifetimes])(uint64_t size, uint64_t alignment); // nullptr on failure
        void (*deallocate)(void* ptr, uint64_t size, uint64_t alignment);
        void (*trim_thread)();  // gives back unused memory of the calling thread
        void (*trim_process)(); // gives back all unused memory it can reach
        const char* version;    // empty if the library does not tell
    };

    // Names: glibc, tcmalloc, tbbmalloc, cuw3, cuw4, cuw4-categories, cuw4-short-term. cuw4-categories uses the lifetimes, cuw4-short-term
    // calls cuw4_alloc_short_term for everything.
    // The library is ignored for glibc. Fails if it cannot be loaded.
    Adapter load_adapter(const char* name, const char* library);
}
