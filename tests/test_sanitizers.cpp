#include "cuw4/base/sanitizers.hpp"

#include <atomic>

#include <gtest/gtest.h>

#include "common/threads.hpp"

using namespace cuw4;

TEST(SanitizersDeathTest, PoisonedMemoryIsNotAccessible) {
    alignas(16) char memory[64]{};
    volatile char* bytes = memory;
    poison_memory(memory + 16, 32);
    bytes[15] = 1;
    bytes[48] = 1;
    if constexpr (conf_asan_enabled) {
        EXPECT_DEATH(bytes[16] = 1, "use-after-poison");
        EXPECT_DEATH(bytes[47] = 1, "use-after-poison");
    }
    unpoison_memory(memory + 16, 32);
    bytes[16] = 1;
    bytes[47] = 1;
}

// tsan reports a race on data if the annotations do not work
TEST(Sanitizers, AnnotationsReplaceSynchronization) {
    int data = 0;
    std::atomic<bool> ready{false};
    run_threads(2, [&](uint thread) {
        if (thread == 0) {
            data = 1;
            // orders the accesses for hardware, tsan does not support fences
            if constexpr (!conf_tsan_enabled) {
                std::atomic_thread_fence(std::memory_order_release);
            }
            tsan_release(&data);
            ready.store(true, std::memory_order_relaxed);
        } else {
            while (!ready.load(std::memory_order_relaxed)) {
                std::this_thread::yield();
            }
            if constexpr (!conf_tsan_enabled) {
                std::atomic_thread_fence(std::memory_order_acquire);
            }
            tsan_acquire(&data);
            EXPECT_EQ(data, 1);
        }
    });
}
