#include "cuw4/alloc/process.hpp"

#include <pthread.h>

#include "cuw4/base/assert.hpp"

namespace cuw4 {
    constinit ProcessState process_state;
    // gcc does not take the attribute from the declaration
    [[gnu::tls_model("initial-exec")]] constinit thread_local ThreadState thread_state;

    namespace {
        constinit pthread_mutex_t process_lock = PTHREAD_MUTEX_INITIALIZER;

        // Key whose destructor retires the tla. Written before the allocator is published.
        struct ThreadGuard {
            bool enabled{};
            pthread_key_t key{};
        };

        constinit ThreadGuard thread_guard;
        constinit bool handlers_registered = false;
    }

    ProcessLockGuard::ProcessLockGuard() {
        CUW4_CHECK(pthread_mutex_lock(&process_lock) == 0, "cannot take the lock of the process");
    }

    ProcessLockGuard::~ProcessLockGuard() {
        CUW4_CHECK(pthread_mutex_unlock(&process_lock) == 0, "cannot release the lock of the process");
    }

    namespace {
        // Functions below require the lock.

        const AllocatorOptions& load_options_once() {
            if (!process_state.options_loaded) {
                process_state.options = load_options_from_environment();
                process_state.options_loaded = true;
            }
            return process_state.options;
        }

        void create_allocator() {
            AllocatorView view = AllocatorView::create(load_options_once(), process_state.abandoned);
            std::atomic_ref{process_state.allocator}.store(view.allocator, std::memory_order_release);
        }

        void before_fork() {
            pthread_mutex_lock(&process_lock);
            if (!process_state.allocator && load_options_once().allocator.heap_sharing == HeapSharing::Shared) {
                create_allocator();
            }
        }

        void after_fork_in_parent() {
            pthread_mutex_unlock(&process_lock);
        }

        void after_fork_in_child() {
            // The value of the key is inherited too, but it is not used.
            thread_state = {};
            if (process_state.allocator && process_state.options.allocator.heap_sharing == HeapSharing::Private) {
                process_state.abandoned = process_state.allocator;
                process_state.allocator = nullptr;
            }
            pthread_mutex_unlock(&process_lock);
        }

        void on_thread_exit(void*) {
            // there is no tla if the value was set by the parent process
            if (thread_state.tla) {
                TlaRegistryView{current_allocator()}.retire(thread_state.tla);
            }
        }

        // glibc keeps values of the first keys in the thread descriptor, pthread_setspecific calls calloc for the others.
        constexpr pthread_key_t conf_num_embedded_keys = 32;

        void register_handlers() {
            if (handlers_registered) {
                return;
            }
            handlers_registered = true;
            CUW4_CHECK(pthread_atfork(before_fork, after_fork_in_parent, after_fork_in_child) == 0, "cannot register fork handlers");
            if (pthread_key_create(&thread_guard.key, on_thread_exit) == 0) {
                thread_guard.enabled = thread_guard.key < conf_num_embedded_keys;
                if (!thread_guard.enabled) {
                    pthread_key_delete(thread_guard.key);
                }
            }
        }

        [[gnu::constructor(101)]] void on_load() {
            ProcessLockGuard guard;
            register_handlers();
        }
    }

    Allocator* obtain_allocator() {
        if (Allocator* allocator = current_allocator()) {
            return allocator;
        }
        ProcessLockGuard guard;
        if (!process_state.allocator) {
            // constructors of a statically linked program may run before on_load
            register_handlers();
            create_allocator();
        }
        return process_state.allocator;
    }

    ThreadLocalAllocator* start_thread() {
        Allocator* allocator = obtain_allocator();
        ThreadLocalAllocator* tla = allocator ? TlaRegistryView{allocator}.acquire() : nullptr;
        thread_state = {.tla = tla, .refused = !tla};
        if (tla && thread_guard.enabled) {
            // any value except nullptr
            CUW4_CHECK(pthread_setspecific(thread_guard.key, tla) == 0, "cannot set the thread guard");
        }
        return tla;
    }

    const AllocatorOptions& process_options() {
        ProcessLockGuard guard;
        return load_options_once();
    }
}
