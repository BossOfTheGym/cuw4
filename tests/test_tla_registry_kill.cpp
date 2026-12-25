// A process that uses a shared heap is killed at every point of an operation. What it may break is stated in tla_registry.hpp.

#include <algorithm>
#include <functional>
#include <latch>
#include <ostream>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "common/allocators.hpp"
#include "common/single_step.hpp"

using namespace cuw4;

namespace {
    struct Allocation {
        void* ptr{};
        uint64 size{};
    };

    // Allocator in a shared heap with tlas in various states, all their owners are dead.
    struct KillTest {
        static AllocatorOptions options() {
            AllocatorOptions options = with_diagnostics(small_options(HeapSharing::Shared));
            options.allocator.max_threads = 16;
            return options;
        }

        KillTest() : test{options()} {}

        // Threads that live at the same time, each of them leaves an allocation.
        void add_threads(uint num_threads, uint64 size, bool retired) {
            std::latch ready{num_threads};
            std::vector<std::thread> threads;
            allocations.resize(num_threads);
            for (uint i = 0; i < num_threads; i++) {
                threads.emplace_back([&, i] {
                    TlaUser user = test.mortal_user();
                    allocations[i] = {user.allocate(size), size};
                    ready.arrive_and_wait();
                    if (retired) {
                        test.registry.retire(user.view.tla);
                    }
                });
            }
            for (std::thread& thread : threads) {
                thread.join();
            }
        }

        TestAllocator test;
        std::vector<Allocation> allocations;
    };

    struct Scenario {
        const char* name;
        std::function<void(KillTest&)> prepare;
        std::function<bool(KillTest&)> job;
        // tlas that stay occupied because their memory has not been freed: the process was killed before that
        uint64 max_pinned{};
    };

    void PrintTo(const Scenario& scenario, std::ostream* out) {
        *out << scenario.name;
    }

    struct TlaRegistryKill : testing::TestWithParam<Scenario> {};

    void check_after_kill(KillTest& state, uint64 max_pinned) {
        TestAllocator& test = state.test;
        TlaUser nobody{{test.view.allocator, nullptr}};
        for (const Allocation& allocation : state.allocations) {
            nobody.view.deallocate(allocation.ptr, allocation.size, 16);
        }
        test.cleanup_all();

        AllocatorStats stats = test.stats();
        ASSERT_EQ(stats.tlas.alive + stats.tlas.dying, 0u);
        ASSERT_LE(stats.tlas.corrupted, 2u);
        ASSERT_LE(stats.tlas.dead, max_pinned);
        if (occupied_tlas(stats) == 0) {
            ASSERT_LE(used_chunks(stats), 1u);
        }

        // at most one slot is lost, everything else can be used
        const uint64 num_slots = test.view.allocator->options.allocator.max_threads;
        const uint64 num_occupied = stats.tlas.corrupted;
        uint64 num_acquired = 0;
        while (ThreadLocalAllocator* tla = test.registry.acquire()) {
            test.owned.push_back(tla);
            num_acquired++;
            TlaUser user{{test.view.allocator, tla}};
            void* ptr = user.allocate(100);
            ASSERT_NE(ptr, nullptr);
            user.deallocate(ptr, 100);
            user.release_idle();
        }
        ASSERT_GE(num_acquired + num_occupied + 1, num_slots);
        ASSERT_LE(num_acquired + num_occupied, num_slots);
    }

    // work of a thread of the killed process
    TlaUser acquire(KillTest& state) {
        return state.test.mortal_user();
    }
}

INSTANTIATE_TEST_SUITE_P(Scenario, TlaRegistryKill, testing::Values(
    Scenario{
        "acquire_new",
        [](KillTest&) {},
        [](KillTest& state) { return acquire(state).view.tla != nullptr; }
    },
    Scenario{
        "acquire_dying",
        [](KillTest& state) { state.add_threads(4, 100, true); },
        [](KillTest& state) { return acquire(state).view.tla != nullptr; }
    },
    Scenario{
        "acquire_orphan",
        [](KillTest& state) { state.add_threads(1, 100, false); },
        [](KillTest& state) { return acquire(state).view.tla != nullptr; }
    },
    Scenario{
        "cleanup_dying",
        [](KillTest& state) { state.add_threads(4, 100, true); },
        [](KillTest& state) { state.test.registry.cleanup(); return true; }
    },
    Scenario{
        "cleanup_empty",
        [](KillTest& state) {
            state.add_threads(3, 5000, true);
            for (const Allocation& allocation : state.allocations) {
                TlaMemoryView{state.test.view.allocator, nullptr}.deallocate(allocation.ptr, allocation.size, 16);
            }
            state.allocations.clear();
        },
        [](KillTest& state) { state.test.registry.cleanup(); return true; }
    },
    Scenario{
        "allocate_and_retire",
        [](KillTest&) {},
        [](KillTest& state) {
            TlaUser user = acquire(state);
            void* first = user.allocate(100);
            void* second = user.allocate(100000);
            if (!first || !second) {
                return false;
            }
            user.deallocate(first, 100);
            user.deallocate(second, 100000);
            state.test.registry.retire(user.view.tla);
            return true;
        },
        1
    },
    Scenario{
        "remote_free",
        [](KillTest& state) { state.add_threads(1, 100, true); },
        [](KillTest& state) {
            TlaMemoryView{state.test.view.allocator, nullptr}.deallocate(state.allocations[0].ptr, 100, 16);
            return true;
        },
        1
    }
));

TEST_P(TlaRegistryKill, EveryPoint) {
    const Scenario& scenario = GetParam();
    // the number of instructions of all runs together, a step takes several microseconds
    constexpr uint64 max_total_steps = 150000;

    uint64 total_steps = 0;
    {
        KillTest state;
        scenario.prepare(state);
        StepResult result = run_steps([&] { return scenario.job(state); }, ~uint64{}, total_steps);
        if (result == StepResult::NotPermitted) {
            GTEST_SKIP() << "the system does not permit to trace a child";
        }
        ASSERT_EQ(result, StepResult::Finished);
    }

    const uint64 num_points = std::clamp<uint64>(2 * max_total_steps / total_steps, 10, total_steps);
    for (uint64 i = 0; i < num_points; i++) {
        KillTest state;
        scenario.prepare(state);
        uint64 num_steps = 0;
        uint64 limit = total_steps * i / num_points;
        StepResult result = run_steps([&] { return scenario.job(state); }, limit, num_steps);
        ASSERT_TRUE(result == StepResult::Killed || result == StepResult::Finished) << "point " << limit;
        if (scenario.max_pinned) {
            // it is not known if the memory has been freed
            state.allocations.clear();
        }
        check_after_kill(state, scenario.max_pinned);
        if (HasFatalFailure()) {
            FAIL() << "killed after " << limit << " instructions of " << total_steps;
        }
    }
}
