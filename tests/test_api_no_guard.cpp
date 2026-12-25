// The library is loaded when the first pthread keys are already occupied. libc would allocate memory for the value of another
// key, so there is no thread guard then: tlas of dead threads are found by the inspection of slots.

#include <latch>
#include <thread>

#include <gtest/gtest.h>
#include <pthread.h>

#include "common/api.hpp"
#include "common/malloc_counter.hpp"

using namespace cuw4;

namespace {
    // the number of keys that need no allocation in glibc
    constexpr uint32 num_keys = 32;

    void occupy_keys() {
        pthread_key_t key;
        for (uint32 i = 0; i < num_keys; i++) {
            pthread_key_create(&key, nullptr);
        }
    }

    // runs before constructors of shared libraries
    [[gnu::section(".preinit_array"), gnu::used]] void (*const preinit)() = occupy_keys;
}

TEST(ApiNoGuard, TlasOfDeadThreadsAreFound) {
    for (uint32 i = 0; i < 100; i++) {
        uint64 num_calls = 1;
        std::thread{[&] {
            num_calls = num_malloc_calls;
            cuw4_free(cuw4_alloc(1 << 20, 16), 1 << 20, 16);
            num_calls = num_malloc_calls - num_calls;
        }}.join();
        ASSERT_EQ(num_calls, 0u);
        // not retired
        ASSERT_EQ(allocator_stats().tlas_dying, 0u);
    }
    EXPECT_LE(allocator_stats().tlas_alive + allocator_stats().tlas_dead, 10u);
    cleanup_all();
    EXPECT_EQ(allocator_stats().tlas_alive, 0u);
    EXPECT_EQ(used_chunks(allocator_stats().rca), 0u);
}

// Shows what is avoided. If it fails the limit in process.cpp is wrong.
TEST(ApiNoGuard, LibcAllocatesForTheNextKey) {
    pthread_key_t key;
    ASSERT_EQ(pthread_key_create(&key, nullptr), 0);
    uint64 num_calls = num_malloc_calls;
    pthread_setspecific(key, &key);
    EXPECT_EQ(num_malloc_calls - num_calls, 1u);
}
