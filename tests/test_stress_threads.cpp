// Threads that come and go and free memory of each other in different ways.

#include <barrier>
#include <climits>
#include <latch>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <pthread.h>

#include "common/configs.hpp"
#include "common/fresh_process.hpp"
#include "common/threads.hpp"
#include "common/workload.hpp"

using namespace cuw4;

namespace {
    // Big allocations of many threads would take all memory of the machine.
    constexpr uint64 size_limit = 1 << 21;

    struct StressThreads : testing::TestWithParam<TestConfig> {
        static RequestSource source(uint64 seed) {
            return RequestSource{seed, size_limit, GetParam().cutoff};
        }
    };

    // Bounded queue for one producer and one consumer.
    struct Channel {
        static constexpr uint32 capacity = 256;

        bool try_push(const Allocation& allocation) {
            uint32 position = tail.load(std::memory_order_relaxed);
            if (position - head.load(std::memory_order_acquire) == capacity) {
                return false;
            }
            items[position % capacity] = allocation;
            tail.store(position + 1, std::memory_order_release);
            return true;
        }

        bool try_pop(Allocation& allocation) {
            uint32 position = head.load(std::memory_order_relaxed);
            if (position == tail.load(std::memory_order_acquire)) {
                return false;
            }
            allocation = items[position % capacity];
            head.store(position + 1, std::memory_order_release);
            return true;
        }

        std::atomic<uint32> head{};
        std::atomic<uint32> tail{};
        std::atomic<bool> closed{};
        Allocation items[capacity]{};
    };

    void produce(Channel& channel, RequestSource source, uint64 num_allocations) {
        for (uint64 i = 0; i < num_allocations; i++) {
            Allocation allocation = source.allocate();
            while (allocation && !channel.try_push(allocation)) {
                std::this_thread::yield();
            }
        }
        channel.closed = true;
    }

    void consume(Channel& channel) {
        Allocation allocation;
        while (true) {
            bool closed = channel.closed;
            if (channel.try_pop(allocation)) {
                allocation.destroy();
            } else if (closed) {
                return;
            } else {
                std::this_thread::yield();
            }
        }
    }

    pthread_key_t late_key;
    LiveTable* late_table;

    // Works in every iteration of destructors, most of them come after the thread guard. The value is the number of the iteration.
    void work_in_late_destructor(void* value) {
        auto iteration = (uintptr)value;
        // tsan forgets the thread in the last iteration
        if (iteration < _POSIX_THREAD_DESTRUCTOR_ITERATIONS - conf_tsan_enabled) {
            pthread_setspecific(late_key, (void*)(iteration + 1));
        }
        RequestSource source{(uint64)pthread_self() / 4096 + iteration, size_limit};
        for (uint32 i = 0; i < 20; i++) {
            late_table->random_operation(source);
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Config, StressThreads, testing::ValuesIn(test_configs), [](const auto& info) { return info.param.name; });

TEST_P(StressThreads, AllToAll) {
    expect_fresh_success(GetParam().text, [] {
        start_watchdog();
        constexpr uint num_threads = 8;
        LiveTable* table = LiveTable::create();
        std::atomic<uint64> allocated = 0;
        std::atomic<uint64> freed = 0;
        std::latch finish{num_threads};
        run_threads(num_threads, [&](uint thread) {
            RequestSource requests = source(thread);
            for (uint64 i = 0; i < 20000 * test_scale(); i++) {
                table->random_operation(requests);
            }
            finish.arrive_and_wait();
            if (thread == 0) {
                table->drain();
            }
            cuw4_thread_stats_t stats = thread_stats();
            allocated += stats.allocated.bytes;
            freed += stats.freed.bytes + stats.freed_remotely.bytes;
        });
        JOB_CHECK(allocated == freed && allocated != 0);
        require_everything_returned(GetParam().retain);
        return true;
    });
}

// Consumers never allocate. Some of them outlive their producers and the other way around.
TEST_P(StressThreads, ProducersAndConsumers) {
    expect_fresh_success(GetParam().text, [] {
        start_watchdog();
        constexpr uint num_pairs = 4;
        for (uint64 round = 0; round < 3 * test_scale(); round++) {
            std::vector<Channel> channels(num_pairs);
            run_threads(2 * num_pairs, [&](uint thread) {
                Channel& channel = channels[thread / 2];
                if (thread % 2) {
                    consume(channel);
                    JOB_REQUIRE(thread_stats().allocated.count == 0);
                } else {
                    produce(channel, source(round * num_pairs + thread), 5000);
                }
            });
        }
        require_everything_returned(GetParam().retain);
        return true;
    });
}

// Every generation frees what is left from the previous one and leaves its own memory.
TEST_P(StressThreads, MemoryOutlivesItsThread) {
    expect_fresh_success(GetParam().text, [] {
        start_watchdog();
        constexpr uint num_threads = 8;
        std::vector<Allocation> inheritance[num_threads];
        for (uint64 generation = 0; generation < 20 * test_scale(); generation++) {
            std::vector<Allocation> next[num_threads];
            run_threads(num_threads, [&](uint thread) {
                RequestSource requests = source(generation * num_threads + thread);
                for (uint32 i = 0; i < 100; i++) {
                    if (Allocation allocation = requests.allocate()) {
                        next[thread].push_back(allocation);
                    }
                }
                for (Allocation& allocation : inheritance[(thread + 1) % num_threads]) {
                    allocation.destroy();
                }
            });
            std::swap(inheritance, next);
        }
        std::vector<Allocation> last;
        for (const std::vector<Allocation>& allocations : inheritance) {
            last.insert(last.end(), allocations.begin(), allocations.end());
        }
        require_no_overlaps(last);
        for (Allocation& allocation : last) {
            allocation.destroy();
        }
        require_everything_returned(GetParam().retain);
        return true;
    });
}

// Short-lived threads that use the allocator until the very end.
TEST_P(StressThreads, ChurnWithLateDestructors) {
    expect_fresh_success(GetParam().text, [] {
        start_watchdog();
        late_table = LiveTable::create();
        JOB_CHECK(pthread_key_create(&late_key, work_in_late_destructor) == 0);
        run_threads(8, [&](uint thread) {
            for (uint64 i = 0; i < 100 * test_scale(); i++) {
                std::thread{[&] {
                    pthread_setspecific(late_key, (void*)1);
                    // some threads use the allocator for the first time in the destructor
                    if (i % 4) {
                        RequestSource requests = source(i * 8 + thread);
                        for (uint32 op = 0; op < 100; op++) {
                            late_table->random_operation(requests);
                        }
                    }
                }}.join();
            }
        });
        late_table->drain();
        // 16 threads at a time, slots are reused
        cuw4_allocator_stats_t stats = allocator_stats();
        JOB_CHECK(stats.tlas_free + stats.tlas_alive + stats.tlas_dying + stats.tlas_dead <= 256);
        require_everything_returned(GetParam().retain);
        return true;
    });
}

namespace {
    // Four slots, idle threads give everything back only when somebody cleans up after them.
    constexpr const char* few_threads =
        "[allocator]\n"
        "max_threads = 4\n"
        "[rca]\n"
        "region_size_log2 = 25\n"
        "max_chunk_size_log2 = 24\n"
        "splits_log2 = 0\n"
        "[rca_huge]\n"
        "enabled = on\n"
        "page_size_log2 = 12\n"
        "region_size_log2 = 24\n"
        "min_chunk_size_log2 = 22\n"
        "max_chunk_size_log2 = 22\n";
}

// There are always at most max_threads threads. So each of them gets a tla, no matter who is cleaning at this moment.
// Every thread allocates a batch among its usual allocations, then all threads free pieces of all batches in random order.
TEST_P(StressThreads, Batches) {
    expect_fresh_success(GetParam().text, [] {
        start_watchdog();
        constexpr uint num_threads = 6;
        constexpr uint64 max_batch_size = 1 << 18;
        std::vector<Allocation> pieces[num_threads];
        std::vector<Allocation> all;
        std::atomic<uint64> next_piece = 0;
        std::atomic<uint64> num_allocated = 0;
        std::barrier allocated{num_threads, [&]() noexcept {
            all.clear();
            for (std::vector<Allocation>& batch : pieces) {
                all.insert(all.end(), batch.begin(), batch.end());
                batch.clear();
            }
            require_no_overlaps(all);
            Random random{next_piece + 1};
            std::shuffle(all.begin(), all.end(), random);
            num_allocated += all.size();
            next_piece = 0;
        }};
        std::barrier freed{num_threads};
        run_threads(num_threads, [&](uint thread) {
            RequestSource requests = source(thread);
            for (uint64 round = 0; round < 100 * test_scale(); round++) {
                Allocation neighbour = requests.allocate();
                const uint64 size = requests.any_value(1 << 14);
                const uint64 alignment = intpow2(requests.random() % 13);
                const uint64 stride = align(std::max<uint64>(size, 1), std::max<uint64>(alignment, 32));
                const uint64 count = 1 + requests.random() % std::min<uint64>(max_batch_size / stride, 1000);
                auto* batch = (char*)cuw4_alloc_batch(count, size, alignment);
                for (uint64 i = 0; batch && i < count; i++) {
                    Allocation piece{.ptr = batch + i * stride, .size = size, .alignment = alignment};
                    piece.pattern = (uint32)requests.random();
                    JOB_REQUIRE(is_aligned((uintptr)piece.ptr, std::max<uint64>(alignment, 32)));
                    std::memset(piece.ptr, (int)piece.pattern, size);
                    pieces[thread].push_back(piece);
                }
                if (neighbour) {
                    neighbour.destroy();
                }
                allocated.arrive_and_wait();
                for (uint64 i = next_piece++; i < all.size(); i = next_piece++) {
                    all[i].destroy();
                }
                freed.arrive_and_wait();
            }
        });
        JOB_CHECK(num_allocated > 10000);
        require_everything_returned(GetParam().retain);
        return true;
    });
}

TEST(StressThreadLimit, ExactlyMaxThreads) {
    for (const char* reclaim : {"", CUW4_TEST_FREQUENT_RECLAIM}) {
        expect_fresh_success(std::string{few_threads} + reclaim, [] {
            start_watchdog();
            run_threads(4, [](uint thread) {
                for (uint64 i = 0; i < 3000 * test_scale(); i++) {
                    std::thread{[&] {
                        for (uint32 op = 0; op < 1 + (i + thread) % 30; op++) {
                            Allocation allocation = Allocation::create(CUW4_CATEGORY_GENERAL, 100, 16, (uint32)i);
                            JOB_REQUIRE(allocation);
                            allocation.destroy();
                        }
                    }}.join();
                }
            });
            require_everything_returned();
            return true;
        });
    }
}

// Dead threads leave all their memory freed. It is available to others although some threads are cleaning up all the time.
TEST(StressThreadLimit, MemoryOfDeadThreadsIsAvailable) {
    expect_fresh_success(std::string{few_threads} + CUW4_TEST_FREQUENT_RECLAIM, [] {
        start_watchdog();
        constexpr uint64 size = 1 << 22;
        constexpr uint32 num_chunks = 4;
        constexpr uint32 num_cleaners = 2;
        std::atomic<bool> stop = false;
        std::atomic<uint32> num_ready = 0;
        std::vector<std::thread> cleaners;
        for (uint32 i = 0; i < num_cleaners; i++) {
            cleaners.emplace_back([&] {
                cuw4_free(cuw4_alloc(100, 16), 100, 16);
                num_ready++;
                while (!stop) {
                    cuw4_free(cuw4_alloc(100, 16), 100, 16);
                }
            });
        }
        // A new thread may take over the tla of a dead one together with its memory. Cleaners must have got their own ones.
        while (num_ready != num_cleaners) {
            std::this_thread::yield();
        }
        for (uint64 i = 0; i < 1000 * test_scale(); i++) {
            Allocation allocations[num_chunks];
            auto allocate_all = [&] {
                for (Allocation& allocation : allocations) {
                    allocation = Allocation::create(CUW4_CATEGORY_HUGE, size, 16, (uint32)i);
                    JOB_REQUIRE(allocation);
                }
            };
            std::thread{allocate_all}.join();
            for (Allocation& allocation : allocations) {
                allocation.destroy();
            }
            allocate_all();
            for (Allocation& allocation : allocations) {
                allocation.destroy();
            }
            cuw4_reclaim();
        }
        stop = true;
        for (std::thread& cleaner : cleaners) {
            cleaner.join();
        }
        require_everything_returned();
        return true;
    });
}

// More threads than slots: some allocations fail, but nothing is lost and there is progress.
TEST(StressThreadLimit, TooManyThreads) {
    expect_fresh_success(std::string{few_threads} + CUW4_TEST_FREQUENT_RECLAIM, [] {
        start_watchdog();
        LiveTable* table = LiveTable::create();
        std::atomic<uint64> num_refused = 0;
        std::atomic<uint64> num_served = 0;
        run_threads(12, [&](uint thread) {
            for (uint64 i = 0; i < 300 * test_scale(); i++) {
                std::thread{[&] {
                    RequestSource requests{i * 12 + thread, 100000};
                    for (uint32 op = 0; op < 50; op++) {
                        table->random_operation(requests);
                    }
                    (thread_stats().allocated.count ? num_served : num_refused)++;
                }}.join();
            }
        });
        JOB_CHECK(num_served != 0);
        table->drain();
        JOB_CHECK(allocator_stats().tlas_free <= 4);
        require_everything_returned();
        return true;
    });
}

// Pools, arenas in segments and usual arenas in one program. A thread frees a part of its short-lived objects, its neighbour the rest. Of
// the long-lived ones the neighbour frees a half, the others outlive all threads that have allocated them.
TEST_P(StressThreads, AllCategoriesTogether) {
    expect_fresh_success(GetParam().text, [] {
        start_watchdog();
        constexpr uint num_threads = 3;
        // Every size of a pool takes a whole chunk there, and the heap has 30 of them. So many allocations fail, others must not notice it.
        const bool few_chunks = GetParam().cutoff == 1 << 21;
        constexpr uint32 num_short_lived = 200;
        // some sizes are too big for segments
        auto random_size = [](Random& random) { return random() % 100 ? 1 + random() % 2000 : 1 + random() % (1 << 17); };
        std::vector<Channel> channels(num_threads);
        std::vector<Allocation> survivors[num_threads];
        std::latch finish{num_threads};
        run_threads(num_threads, [&](uint thread) {
            Random random{thread + 1};
            Channel& to_neighbour = channels[thread];
            Channel& from_neighbour = channels[(thread + 1) % num_threads];
            std::vector<Allocation> short_lived(num_short_lived);
            uint64 num_failed = 0;
            auto free_foreign = [&] {
                Allocation allocation;
                while (from_neighbour.try_pop(allocation)) {
                    allocation.destroy();
                }
            };
            auto pass = [&](const Allocation& allocation) {
                while (!to_neighbour.try_push(allocation)) {
                    free_foreign();
                    std::this_thread::yield();
                }
            };
            for (uint64 i = 0; i < 20000 * test_scale(); i++) {
                Allocation& allocation = short_lived[random() % num_short_lived];
                if (allocation && random() % 2) {
                    pass(allocation);
                } else if (allocation) {
                    allocation.destroy();
                }
                const cuw4_category category = random() % 2 ? CUW4_CATEGORY_SHORT_TERM : CUW4_CATEGORY_GENERAL;
                allocation = Allocation::create(category, random_size(random), 16, random());
                num_failed += !allocation;
                if (i % 64 == 0) {
                    Allocation long_lived = Allocation::create(CUW4_CATEGORY_LONG_TERM, random_size(random), 16, random());
                    if (!long_lived) {
                        num_failed++;
                    } else if (i % 128) {
                        pass(long_lived);
                    } else {
                        survivors[thread].push_back(long_lived);
                    }
                }
                free_foreign();
            }
            JOB_REQUIRE(num_failed == 0 || few_chunks);
            for (cuw4_category category : {CUW4_CATEGORY_GENERAL, CUW4_CATEGORY_SHORT_TERM, CUW4_CATEGORY_LONG_TERM}) {
                JOB_REQUIRE(thread_stats().chunks[category].count != 0 || few_chunks);
            }
            for (Allocation& allocation : short_lived) {
                if (allocation) {
                    pass(allocation);
                }
            }
            to_neighbour.closed = true;
            while (!from_neighbour.closed) {
                free_foreign();
                std::this_thread::yield();
            }
            free_foreign();
            finish.arrive_and_wait();
        });
        std::vector<Allocation> all;
        for (std::vector<Allocation>& allocations : survivors) {
            all.insert(all.end(), allocations.begin(), allocations.end());
        }
        require_no_overlaps(all);
        for (Allocation& allocation : all) {
            allocation.destroy();
        }
        require_everything_returned(GetParam().retain);
        return true;
    });
}
