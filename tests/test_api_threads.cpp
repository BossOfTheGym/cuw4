// Life of threads that use the public interface.

#include <climits>
#include <latch>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <pthread.h>
#include <unistd.h>

#include "common/api.hpp"
#include "common/fresh_process.hpp"
#include "common/threads.hpp"
#include "cuw4/base/sanitizers.hpp"

using namespace cuw4;

namespace {
    // Allocates and checks memory, returns false on failure.
    bool work(uint32 num_blocks = 100) {
        std::vector<Block> blocks;
        for (uint32 i = 0; i < num_blocks; i++) {
            blocks.push_back(Block::create(i * 37 % 5000, i));
        }
        bool valid = true;
        for (Block& block : blocks) {
            valid &= block.destroy();
        }
        return valid;
    }

    // tsan forgets the thread in the last iteration
    constexpr uint32 num_iterations = _POSIX_THREAD_DESTRUCTOR_ITERATIONS - conf_tsan_enabled;

    // Uses the allocator in a destructor of a key in all iterations made by libc, the thread guard is destroyed in the first one.
    struct LateUser {
        uint32 num_calls{};
        bool failed{};
        Block block{};
    };

    pthread_key_t late_key;

    void on_late_key(void* value) {
        auto* user = (LateUser*)value;
        user->failed |= !work() || (user->num_calls && !user->block.destroy());
        user->num_calls++;
        user->block = Block::create(1000, user->num_calls);
        if (user->num_calls < num_iterations) {
            pthread_setspecific(late_key, value);
        }
    }
}

TEST(ApiThreads, EveryThreadHasItsOwnTla) {
    expect_fresh_success("", [] {
        std::latch started{8};
        std::latch checked{8};
        run_threads(8, [&](uint i) {
            Block block = Block::create(1000, i);
            started.arrive_and_wait();
            bool valid = allocator_stats().tlas_alive == 8;
            checked.arrive_and_wait();
            if (!valid || !block.destroy() || !work()) {
                _exit(1);
            }
        });
        cleanup_all();
        JOB_CHECK(allocator_stats().tlas_free == 8 && used_chunks(allocator_stats().rca) == 0);
        return true;
    });
}

// The guard retires the tla before the death of the thread, so its memory is released without any cleanup.
TEST(ApiThreads, GuardReleasesIdleMemory) {
    expect_fresh_success("", [] {
        std::thread{[] { cuw4_free(cuw4_alloc(1 << 20, 16), 1 << 20, 16); }}.join();
        JOB_CHECK(allocator_stats().tlas_dying == 1 && used_chunks(allocator_stats().rca) == 0);
        return true;
    });
}

TEST(ApiThreads, ThreadLocalDestructors) {
    expect_fresh_success("", [] {
        static bool valid = false;
        struct User {
            ~User() {
                valid = block.destroy() && work();
            }
            Block block;
        };
        std::thread{[] {
            // constructed before the first operation of the thread
            thread_local User user;
            user.block = Block::create(1000, 7);
        }}.join();
        JOB_CHECK(valid);
        cleanup_all();
        JOB_CHECK(allocator_stats().tlas_free == 1 && used_chunks(allocator_stats().rca) == 0);
        return true;
    });
}

TEST(ApiThreads, KeyDestructors) {
    expect_fresh_success("", [] {
        JOB_CHECK(pthread_key_create(&late_key, on_late_key) == 0);
        // the second thread uses the allocator for the first time in the destructor
        for (bool use_before : {true, false}) {
            LateUser user;
            std::thread{[&] {
                pthread_setspecific(late_key, &user);
                user.failed = use_before && !work();
            }}.join();
            JOB_CHECK(user.num_calls == num_iterations && !user.failed);
            JOB_CHECK(user.block.destroy());
        }
        cleanup_all();
        JOB_CHECK(allocator_stats().tlas_free >= 1 && allocator_stats().tlas_alive == 1);
        cuw4_reclaim();
        JOB_CHECK(used_chunks(allocator_stats().rca) == 0);
        return true;
    });
}

TEST(ApiThreads, MemoryOutlivesItsThread) {
    expect_fresh_success("", [] {
        std::vector<Block> blocks(100);
        std::thread{[&] {
            for (uint32 i = 0; i < blocks.size(); i++) {
                blocks[i] = Block::create(i * 100, i);
            }
        }}.join();
        for (Block& block : blocks) {
            JOB_CHECK(block.destroy());
        }
        cleanup_all();
        cuw4_reclaim();
        JOB_CHECK(used_chunks(allocator_stats().rca) == 0);
        return true;
    });
}

TEST(ApiThreads, ThreadThatOnlyFrees) {
    expect_fresh_success("", [] {
        Block block = Block::create(1000, 1);
        cuw4_thread_stats_t stats;
        std::thread{[&] {
            block.destroy();
            stats = thread_stats();
        }}.join();
        JOB_CHECK(stats.freed_remotely.count == 1 && stats.allocated.count == 0);
        return true;
    });
}

// Without a tla a thread cannot allocate but can free.
TEST(ApiThreads, TooManyThreads) {
    expect_fresh_success("[allocator]\nmax_threads = 2\n", [] {
        Block blocks[2] = {Block::create(1000, 1), Block::create(1000, 2)};
        std::latch occupied{1};
        std::latch finished{1};
        std::thread second{[&] {
            Block block = Block::create(10, 1);
            occupied.count_down();
            finished.wait();
            block.destroy();
        }};
        occupied.wait();

        bool valid = true;
        std::thread third{[&] {
            valid = blocks[0].destroy() && !cuw4_alloc(16, 16) && blocks[1].destroy() && !cuw4_alloc(16, 16);
            valid = valid && thread_stats().freed_remotely.count == 0;
            cuw4_reclaim();
            cuw4_cleanup();
            finished.count_down();
            second.join();
            // there is a place now
            valid = valid && work();
        }};
        third.join();
        JOB_CHECK(valid);
        cuw4_reclaim();
        JOB_CHECK(thread_stats().reclaimed.bytes == 2 * 1008);
        return true;
    });
}

// A request to cancel the thread must not leave the lock of the process or the tla in the middle of an operation.
TEST(ApiThreads, NothingIsCancellationPoint) {
    expect_fresh_success("wrong_key = 1\n", [] {
        alarm(60); // the lock may stay locked forever
        bool valid = false;
        std::thread{[&] {
            pthread_cancel(pthread_self());
            uint64_t size_log2;
            cuw4_huge_page_sizes(&size_log2, 1);
            valid = work();
            cuw4_reclaim();
            cuw4_cleanup();
        }}.join();
        JOB_CHECK(valid && work());
        cleanup_all();
        JOB_CHECK(allocator_stats().tlas_corrupted == 0 && allocator_stats().tlas_alive == 1);
        return true;
    }, "unknown key");
}

// The only chunk belongs to a dead thread.
TEST(ApiThreads, MemoryOfDeadThreadsIsTheLastReserve) {
    constexpr const char* config =
        "[reclaim]\n"
        "dead_period = 1000000\n"
        "[rca_huge]\n"
        "enabled = on\n"
        "page_size_log2 = 12\n"
        "region_size_log2 = 22\n"
        "min_chunk_size_log2 = 22\n"
        "max_chunk_size_log2 = 22\n";
    expect_fresh_success(config, [] {
        void* own = cuw4_alloc(16, 16);
        void* huge = nullptr;
        std::thread{[&] { huge = cuw4_alloc_huge(1 << 22, 16); }}.join();
        JOB_CHECK(own && huge);
        JOB_CHECK(!cuw4_alloc_huge(1 << 22, 16));
        cuw4_free(huge, 1 << 22, 16);
        JOB_CHECK(cuw4_alloc_huge(1 << 22, 16) == huge);
        return true;
    });
}

TEST(ApiThreads, Churn) {
    expect_fresh_success("", [] {
        run_threads(8, [](uint) {
            for (uint32 i = 0; i < 100; i++) {
                std::thread{[] {
                    if (!work(20)) {
                        _exit(1);
                    }
                }}.join();
            }
        });
        // tlas are reused
        cuw4_allocator_stats_t stats = allocator_stats();
        JOB_CHECK(stats.tlas_free + stats.tlas_alive + stats.tlas_dying + stats.tlas_dead <= 64);
        cleanup_all();
        JOB_CHECK(used_chunks(allocator_stats().rca) == 0);
        return true;
    });
}
