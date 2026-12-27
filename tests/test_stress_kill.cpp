// Processes that use a shared heap are killed with SIGKILL. Survivors continue to work, and nothing is lost except for what is
// stated in tla_registry.hpp and tla_view.hpp:
// * a killed thread corrupts its own tla and the one it was cleaning, if it was in the middle of an operation;
// * an arena with an interrupted free may never be reclaimed, its tla never becomes empty then;
// * a chunk and a slot of a tla may be lost on the way between their owner and their pool.

#include <algorithm>
#include <chrono>
#include <functional>
#include <ostream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <sys/prctl.h>

#include "common/configs.hpp"
#include "common/fresh_process.hpp"
#include "common/single_step.hpp"
#include "common/threads.hpp"
#include "common/workload.hpp"

using namespace cuw4;

namespace {
    // 272 MiB: what is lost is never given back, so only the size of the heap limits the memory that the test can take. About 150 killed threads
    // take up to 210 MiB with them. The rest must be enough for the survivors: a thread without any memory gets none if others hold all of it.
    constexpr const char* kill_config =
        "[allocator]\n"
        "heap_sharing = shared\n"
        "max_threads = 1024\n"
        "size_cutoff_log2 = 12\n"
        "[rca]\n"
        "region_size_log2 = 25\n"
        "min_chunk_size_log2 = 14\n"
        "max_chunk_size_log2 = 21\n"
        "splits_log2 = 3\n"
        "[pool]\n"
        "max_size_log2 = 12\n"
        "segment_size_log2 = 13\n"
        "[segment_arena]\n"
        "max_size_log2 = 12\n"
        "segment_size_log2 = 13\n"
        CUW4_TEST_SMALL_HUGE
        "[reclaim]\n"
        "retired_period = 8\n"
        "dead_period = 8\n"
        "max_arenas_per_reclaim = 4\n";

    uint64 owned_chunks(const cuw4_allocator_stats_t& stats) {
        uint64 owned = stats.cached_chunks.count;
        for (const cuw4_amount& chunks : stats.chunks) {
            owned += chunks.count;
        }
        return owned;
    }

    // Killed processes leave many slots that are not used anymore, each cleanup inspects only one and reclaims only several arenas.
    // So the cleanup is repeated until nothing changes.
    void visit_all_slots() {
        for (uint64 used_before = ~uint64{};;) {
            cuw4_allocator_stats_t stats = allocator_stats();
            cleanup_all((uint32)(stats.tlas_free + stats.tlas_alive + stats.tlas_dying + stats.tlas_dead + stats.tlas_corrupted));
            uint64 used = used_chunks(allocator_stats());
            if (used >= used_before) {
                return;
            }
            used_before = used;
        }
    }

    // Chunks that belong neither to the rca nor to any tla.
    int64 lost_chunks(const cuw4_allocator_stats_t& stats) {
        return (int64)used_chunks(stats) - (int64)owned_chunks(stats);
    }

    bool kill_processes(uint64 heap) {
        start_watchdog();
        JOB_CHECK(pools_are_used() && segment_arenas_are_used());
        constexpr uint64 size_limit = 1 << 18;
        constexpr uint num_processes = 3;
        // tsan takes synchronization through another process for a race, a process with one thread has nothing to be confused with
        constexpr uint num_survivors = conf_tsan_enabled ? 1 : 3;
        constexpr uint num_process_threads = conf_tsan_enabled ? 1 : 2;
        constexpr uint64 min_rounds = 30;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{60};

        LiveTable* table = LiveTable::create();
        std::atomic<bool> stop = false;
        std::vector<std::thread> survivors;
        for (uint i = 0; i < num_survivors; i++) {
            survivors.emplace_back([&, i] {
                for (uint64 generation = 0; !stop; generation++) {
                    std::thread{[&] {
                        RequestSource source{generation * num_survivors + i, size_limit};
                        for (uint32 op = 0; op < 5000 && !stop; op++) {
                            table->random_operation(source);
                        }
                    }}.join();
                }
            });
        }

        Random random{heap + 42};
        uint64 num_killed_threads = 0;
        uint64 num_forgotten = 0;
        // whether something is killed in the middle of an operation depends on the scheduler, it has to happen at least once
        for (uint64 round = 0; round < min_rounds || !allocator_stats().tlas_corrupted; round++) {
            if (std::chrono::steady_clock::now() > deadline && round >= min_rounds) {
                fprintf(stderr, "nothing was killed in the middle of an operation in %lu rounds\n", round);
                _exit(1);
            }
            pid_t children[num_processes];
            for (uint i = 0; i < num_processes; i++) {
                children[i] = start_child([&] {
                    // the work is endless
                    prctl(PR_SET_PDEATHSIG, SIGKILL);
                    start_watchdog();
                    auto work = [&](uint thread) {
                        for (uint64 generation = 0;; generation++) {
                            auto job = [&] {
                                RequestSource source{((round * 16 + i) * 16 + thread) * 1000 + generation, size_limit};
                                for (uint32 op = 0; op < 500; op++) {
                                    table->random_operation(source);
                                }
                            };
                            // tsan does not support new threads in the child
                            if (conf_tsan_enabled) {
                                job();
                            } else {
                                std::thread{job}.join();
                            }
                        }
                    };
                    if (conf_tsan_enabled) {
                        work(0);
                    } else {
                        run_threads(num_process_threads, work);
                    }
                    return false;
                });
                JOB_REQUIRE(children[i] > 0);
            }
            usleep(1000 + random() % 20000);
            for (pid_t child : children) {
                kill(child, SIGKILL);
            }
            for (pid_t child : children) {
                int status = 0;
                JOB_REQUIRE(waitpid(child, &status, 0) == child);
                JOB_REQUIRE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
                num_forgotten += table->forget(child);
            }
            num_killed_threads += num_processes * num_process_threads;
        }
        stop = true;
        for (std::thread& survivor : survivors) {
            survivor.join();
        }
        table->drain();
        visit_all_slots();
        cuw4_reclaim();

        cuw4_allocator_stats_t stats = allocator_stats();
        JOB_CHECK(num_forgotten <= num_killed_threads);
        JOB_CHECK(stats.tlas_corrupted <= 2 * num_killed_threads);
        JOB_CHECK(stats.tlas_alive <= 1 && stats.tlas_dying == 0);
        // memory whose allocation or free was interrupted
        JOB_CHECK(stats.tlas_dead <= num_forgotten);
        JOB_CHECK(std::abs(lost_chunks(stats)) <= (int64)num_killed_threads);

        // what is left works as usual and nothing more is lost
        run_threads(4, [&](uint thread) {
            RequestSource source{thread, size_limit};
            for (uint32 op = 0; op < 20000; op++) {
                table->random_operation(source);
            }
            JOB_REQUIRE(thread_stats().allocated.count != 0);
        });
        table->drain();
        visit_all_slots();
        cuw4_reclaim();
        cuw4_allocator_stats_t last_stats = allocator_stats();
        JOB_CHECK(last_stats.tlas_corrupted == stats.tlas_corrupted && last_stats.tlas_dead <= stats.tlas_dead);
        JOB_CHECK(used_chunks(last_stats) <= used_chunks(stats));
        return true;
    }

    struct StressKill : testing::TestWithParam<const char*> {};
}

INSTANTIATE_TEST_SUITE_P(Diagnostics, StressKill, testing::Values("", CUW4_TEST_DIAGNOSTICS), [](const auto& info) {
    return *info.param ? "On" : "Off";
});

TEST_P(StressKill, SurvivorsContinue) {
    // Every round leaves corrupted tlas, so the number of rounds with one heap is limited.
    for (uint64 heap = 0; heap < test_scale(); heap++) {
        expect_fresh_success(std::string{kill_config} + GetParam(), [&] { return kill_processes(heap); });
    }
}

namespace {
    // Work of a process that is killed at every point of it. All processes use the same heap one after another.
    struct Scenario {
        const char* name;
        std::function<void(Allocation&)> prepare; // the parent may leave something for the child
        std::function<bool(Allocation&)> job;
    };

    void PrintTo(const Scenario& scenario, std::ostream* out) {
        *out << scenario.name;
    }

    struct KillEveryPoint : testing::TestWithParam<Scenario> {};

    void nothing(Allocation&) {}

    void leave_allocation(Allocation& allocation) {
        allocation = Allocation::create(CUW4_CATEGORY_GENERAL, 100, 16, 1);
        JOB_REQUIRE(allocation);
    }

    // With kill_config a segment pool has 3 chunks of this size in 2 segments. An arena in a segment has place for one.
    constexpr uint64 segment_test_size = 4096;

    // of several chunks of the rca, a child knows the addresses
    void* left_segments[5];

    template<Allocation::AllocFunction alloc>
    void leave_segments(Allocation&) {
        for (void*& ptr : left_segments) {
            ptr = alloc(segment_test_size, 16);
            JOB_REQUIRE(ptr);
        }
    }

    bool free_left_segments(Allocation&) {
        for (void* ptr : left_segments) {
            cuw4_free(ptr, segment_test_size, 16);
        }
        return true;
    }

    // segments and chunks with segments are created, become full, come back and are released
    template<Allocation::AllocFunction alloc>
    bool use_segments(Allocation&) {
        void* ptrs[8];
        for (void*& ptr : ptrs) {
            ptr = alloc(segment_test_size, 16);
            if (!ptr) {
                return false;
            }
        }
        for (uint32 i = 0; i < 8; i++) {
            cuw4_free(ptrs[i * 3 % 8], segment_test_size, 16);
        }
        cuw4_reclaim();
        return true;
    }

    // the thread that has allocated the memory is dead
    void leave_orphan(Allocation& allocation) {
        std::thread{[&] { leave_allocation(allocation); }}.join();
    }
}

INSTANTIATE_TEST_SUITE_P(Scenario, KillEveryPoint, testing::Values(
    Scenario{"first_allocation", nothing, [](Allocation&) { return cuw4_alloc(100, 16) != nullptr; }},
    Scenario{"allocate_and_free", nothing, [](Allocation&) {
        for (uint64 size : {100, 100000}) {
            void* ptr = cuw4_alloc(size, 16);
            if (!ptr) {
                return false;
            }
            cuw4_free(ptr, size, 16);
        }
        cuw4_reclaim();
        return true;
    }},
    Scenario{"pools", nothing, use_segments<cuw4_alloc>},
    Scenario{"free_pools_of_parent", leave_segments<cuw4_alloc>, free_left_segments},
    Scenario{"segment_arenas", nothing, use_segments<cuw4_alloc_short_term>},
    Scenario{"free_segment_arenas_of_parent", leave_segments<cuw4_alloc_short_term>, free_left_segments},
    Scenario{"batch", nothing, [](Allocation&) {
        for (uint64 count : {3, 20}) {
            auto* batch = (char*)cuw4_alloc_batch(count, 100, 256);
            if (!batch) {
                return false;
            }
            for (uint64 i = 0; i < count; i++) {
                cuw4_free(batch + i * 256, 100, 256);
            }
        }
        return true;
    }},
    Scenario{"huge", nothing, [](Allocation&) {
        void* ptr = cuw4_alloc_huge(1 << 21, 16);
        cuw4_free(ptr, 1 << 21, 16);
        cuw4_reclaim();
        // there may be none after several losses
        return true;
    }},
    // the last allocation cleans up after all dead threads and fails, chunks of the previous processes are not freed
    Scenario{"exhaust_and_cleanup", leave_orphan, [](Allocation& allocation) {
        cuw4_free(allocation.ptr, allocation.size, allocation.alignment);
        bool failed = false;
        for (uint32 i = 0; i < 3; i++) {
            failed = !cuw4_alloc_huge(1 << 22, 16);
        }
        return failed;
    }},
    Scenario{"free_memory_of_parent", leave_allocation, [](Allocation& allocation) {
        cuw4_free(allocation.ptr, allocation.size, allocation.alignment);
        return true;
    }},
    Scenario{"free_and_cleanup_orphan", leave_orphan, [](Allocation& allocation) {
        cuw4_free(allocation.ptr, allocation.size, allocation.alignment);
        for (uint32 i = 0; i < 3; i++) {
            cuw4_cleanup();
        }
        return true;
    }}
), [](const auto& info) { return std::string{info.param.name}; });

TEST_P(KillEveryPoint, LossIsLimited) {
    // the number of instructions of all runs together, a step takes several microseconds
    static constexpr uint64 max_total_steps = 150000;
    if (!can_trace_children()) {
        GTEST_SKIP() << "the system does not permit to trace a child";
    }
    expect_fresh_success(std::string{kill_config} + CUW4_TEST_DIAGNOSTICS, [] {
        start_watchdog();
        const Scenario& scenario = GetParam();
        // the heap is in use already
        cuw4_free(cuw4_alloc(16, 16), 16, 16);
        JOB_CHECK(pools_are_used() && segment_arenas_are_used());

        Allocation allocation;
        scenario.prepare(allocation);
        uint64 total_steps = 0;
        JOB_CHECK(run_steps([&] { return scenario.job(allocation); }, ~uint64{}, total_steps) == StepResult::Finished);

        const uint64 num_points = std::clamp<uint64>(2 * max_total_steps * test_scale() / total_steps, 10, total_steps);
        for (uint64 i = 0; i < num_points; i++) {
            visit_all_slots();
            cuw4_reclaim();
            cuw4_allocator_stats_t before = allocator_stats();
            scenario.prepare(allocation);
            uint64 num_steps = 0;
            uint64 limit = total_steps * i / num_points;
            StepResult result = run_steps([&] { return scenario.job(allocation); }, limit, num_steps);
            JOB_CHECK(result == StepResult::Killed || result == StepResult::Finished);

            // the parent works
            Allocation own = Allocation::create(CUW4_CATEGORY_GENERAL, 1000, 16, 7);
            JOB_CHECK(own);
            own.destroy();
            visit_all_slots();
            cuw4_reclaim();
            cuw4_allocator_stats_t after = allocator_stats();
            JOB_CHECK(after.tlas_alive == 1 && after.tlas_dying == 0);
            JOB_CHECK(after.tlas_corrupted <= before.tlas_corrupted + 2);
            // the memory left for the child may be not freed
            JOB_CHECK(after.tlas_dead <= before.tlas_dead + 1);
            JOB_CHECK(std::abs(lost_chunks(after) - lost_chunks(before)) <= 1);
        }
        return true;
    });
}
