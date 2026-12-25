#pragma once

// Global state: the allocator of the process and the tla of the thread.
//
// Process: the allocator is created by the first operation. The lock protects its creation and the options.
//
// Thread: a tla is acquired by the first operation. A destructor of a pthread key (thread guard) retires it. The thread still
// holds the lock of the tla and may use it in destructors that run later. The guard is not necessary: a tla that was not retired is
// found by the inspection of slots, see tla_registry.hpp, but its idle memory is released later.
//
// Fork: the handlers take the lock, so the child never sees it taken by a thread that does not exist there.
// * The child never uses the tla of the parent.
// * private heap: the allocator becomes abandoned, a new one is created by the first operation of the child. The options are
//   inherited, the config is not read again. A child that does not use the allocator changes nothing, so nested forks make a
//   chain only of allocators that were used.
// * shared heap: the allocator is created before the fork if there is none. Otherwise the parent and the child would create two.
//
// The handlers and the key are registered when the library is loaded. This is early for good reasons:
// * the handlers surround handlers registered later: those can allocate;
// * libc does not need malloc for the first keys and the first handlers.
//
// Everything is initialized statically and never destroyed: the allocator may be used before and after main.

#include <atomic>

#include <pthread.h>

#include "cuw4/alloc/tla_registry.hpp"

namespace cuw4 {
    struct ProcessState {
        Allocator* allocator{}; // atomic, changed under the lock

        pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
        Allocator* abandoned{}; // allocator of the parent if the heap is private
        AllocatorOptions options{};
        bool options_loaded{};

        // written before the allocator is published
        bool handlers_registered{};
        bool guard_enabled{};
        pthread_key_t guard{};
    };

    struct ThreadState {
        ThreadLocalAllocator* tla{};
        bool refused{}; // the last attempt to get a tla has failed
    };

    extern constinit ProcessState process_state;
    // initial-exec: other models may allocate memory of the variable with malloc
    [[gnu::tls_model("initial-exec")]] extern constinit thread_local ThreadState thread_state;

    struct ProcessLockGuard {
        ProcessLockGuard();
        ~ProcessLockGuard();

        ProcessLockGuard(const ProcessLockGuard&) = delete;
        ProcessLockGuard& operator=(const ProcessLockGuard&) = delete;
    };

    // nullptr if there is none yet, never nullptr for a thread with a tla
    inline Allocator* current_allocator() {
        return std::atomic_ref{process_state.allocator}.load(std::memory_order_acquire);
    }

    // Creates the allocator if there is none. nullptr if there is not enough memory or address space.
    Allocator* obtain_allocator();

    // Gives a tla to the thread that has none. nullptr on failure.
    ThreadLocalAllocator* start_thread();

    // Loads the options if it is not done yet.
    const AllocatorOptions& process_options();
}
