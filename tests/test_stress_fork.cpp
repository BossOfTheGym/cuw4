// Fork in the middle of everything: from any thread, while others work, several generations deep.

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "common/configs.hpp"
#include "common/fresh_process.hpp"
#include "common/workload.hpp"

using namespace cuw4;

namespace {
    constexpr uint64 size_limit = 1 << 21;
    constexpr uint32 num_generations = 3;

    uint num_other_threads(uint32 generation, bool shared) {
        // tsan does not support new threads in a child of a process with several threads. It also sees only the synchronization inside of
        // its process: if threads of one process are synchronized through another one it reports a race that does not exist.
        if (conf_tsan_enabled && (generation || shared)) {
            return 0;
        }
        return generation ? 2 : 3;
    }

    struct Settings {
        bool shared;
        bool retain;
    };

    // In a shared heap all processes free memory of each other.
    LiveTable* choose_table(LiveTable* parent_table, const Settings& settings) {
        return parent_table && settings.shared ? parent_table : LiveTable::create();
    }

    void live(LiveTable* parent_table, uint32 generation, uint64 seed, const Settings& settings);

    // Works and forks from time to time.
    void fork_and_wait(LiveTable* table, uint32 generation, uint64 seed, const Settings& settings) {
        RequestSource source{seed, size_limit};
        std::vector<Allocation> own;
        for (uint32 i = 0; i < 50; i++) {
            if (Allocation allocation = source.allocate()) {
                own.push_back(allocation);
            }
        }
        const uint64 num_forks = generation == 0 ? 20 * test_scale() : 2;
        for (uint64 i = 0; i < num_forks; i++) {
            pid_t child = start_child([&] {
                start_watchdog();
                JOB_REQUIRE(thread_stats().allocated.count == 0);
                // memory of the thread that forks, it is certain that nobody changes it during the fork
                for (const Allocation& allocation : own) {
                    allocation.check();
                }
                if (!settings.shared) {
                    for (Allocation& allocation : own) {
                        allocation.destroy();
                    }
                    JOB_REQUIRE(allocator_stats().abandoned_frees == own.size());
                }
                live(table, generation + 1, seed * 31 + i + 1, settings);
                return true;
            });
            for (uint32 op = 0; op < 500; op++) {
                table->random_operation(source);
            }
            JOB_REQUIRE(wait_child(child));
        }
        for (Allocation& allocation : own) {
            allocation.destroy();
        }
    }

    // Life of a process. One of its threads forks while the others work, so there is at most one process of every generation.
    void live(LiveTable* parent_table, uint32 generation, uint64 seed, const Settings& settings) {
        LiveTable* table = choose_table(parent_table, settings);
        std::atomic<bool> stop = false;
        auto work = [&](uint64 thread) {
            RequestSource source{seed * 7 + thread, size_limit};
            for (uint32 op = 0; op < 1000 || !stop; op++) {
                table->random_operation(source);
            }
        };
        auto fork_or_work = [&] {
            if (generation + 1 < num_generations) {
                fork_and_wait(table, generation, seed * 7, settings);
            }
            stop = true;
        };
        const uint num_threads = num_other_threads(generation, settings.shared);
        std::vector<std::thread> threads;
        for (uint i = 0; i < num_threads; i++) {
            threads.emplace_back([&, i] {
                // the main thread forks in every second generation
                if (i == 0 && generation % 2 == 0) {
                    fork_or_work();
                } else {
                    work(i);
                }
            });
        }
        if (num_threads == 0 || generation % 2) {
            fork_or_work();
        }
        work(num_threads);
        for (std::thread& thread : threads) {
            thread.join();
        }
        if (table != parent_table) {
            table->drain();
        }
        if (!settings.shared) {
            require_everything_returned(settings.retain);
        }
    }

    struct StressFork : testing::TestWithParam<TestConfig> {};
}

INSTANTIATE_TEST_SUITE_P(Config, StressFork, testing::ValuesIn(test_configs), [](const auto& info) { return info.param.name; });

TEST_P(StressFork, Generations) {
    expect_fresh_success(GetParam().text, [] {
        start_watchdog();
        bool shared = std::string_view{GetParam().text}.find("heap_sharing = shared") != std::string_view::npos;
        live(nullptr, 0, 1, {.shared = shared, .retain = GetParam().retain});
        // processes of a shared heap have left nothing behind
        require_everything_returned(GetParam().retain);
        return true;
    });
}

namespace {
    // 128 MiB
    constexpr const char* relay_config =
        "[allocator]\n"
        "heap_sharing = shared\n"
        "max_threads = 4\n"
        "[rca]\n"
        "region_size_log2 = 25\n"
        "max_chunk_size_log2 = 24\n"
        "splits_log2 = 0\n";
}

// Every process continues the work of its parent, which dies at once. Slots of tlas are enough only if they are reused.
TEST(StressForkShared, RelayRace) {
    expect_fresh_success(relay_config, [] {
        start_watchdog();
        const uint64 num_processes = 100 * test_scale();
        LiveTable* table = LiveTable::create();
        int finish[2];
        JOB_CHECK(pipe(finish) == 0);
        JOB_CHECK(run_child([&] {
            for (uint64 i = 0; i < num_processes; i++) {
                start_watchdog();
                RequestSource source{i, size_limit};
                for (uint32 op = 0; op < 500; op++) {
                    table->random_operation(source);
                }
                JOB_REQUIRE(thread_stats().allocated.count + thread_stats().freed_remotely.count != 0);
                pid_t next = fork();
                JOB_REQUIRE(next >= 0);
                if (next) {
                    _exit(0);
                }
            }
            return write(finish[1], "", 1) == 1;
        }));
        close(finish[1]);
        // nothing can be read if one of the processes has failed: all of them are dead then
        char byte;
        JOB_CHECK(read(finish[0], &byte, 1) == 1 && read(finish[0], &byte, 1) == 0);
        table->drain();
        require_everything_returned();
        return true;
    });
}
