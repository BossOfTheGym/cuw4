#include "cuw4/alloc/tla_registry.hpp"

#include <atomic>
#include <set>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "common/allocators.hpp"
#include "common/checks.hpp"
#include "common/heap_sharing.hpp"
#include "common/processes.hpp"

using namespace cuw4;

namespace {
    constexpr uint64 max_chunk = 1 << 21;

    struct TlaRegistry : testing::TestWithParam<HeapSharing> {
        static AllocatorOptions options() {
            return small_options(GetParam());
        }
    };

    struct SharedTlaRegistry : TlaRegistry {};

    // The thread is dead when this returns.
    template<class Job>
    void run_thread(Job&& job) {
        std::thread{job}.join();
    }

    // what is left of a thread: its tla and an allocation in it
    struct DeadThread {
        ThreadLocalAllocator* tla{};
        void* ptr{};
        uint64 size{};

        ThreadLocalAllocatorView view() const {
            return {tla};
        }

        TlaState state() const {
            return view().state();
        }
    };

    DeadThread run_dead_thread(TestAllocator& test, uint64 size, bool retired) {
        DeadThread thread{.size = size};
        run_thread([&] {
            TlaUser user = test.mortal_user();
            thread.tla = user.view.tla;
            thread.ptr = size ? user.allocate(size) : nullptr;
            if (retired) {
                test.registry.retire(thread.tla);
            }
        });
        return thread;
    }

    // Threads that live at the same time, so every one of them has its own tla.
    std::vector<DeadThread> run_dead_threads(TestAllocator& test, uint num_threads, uint64 size, bool retired) {
        std::vector<DeadThread> dead(num_threads);
        std::vector<std::thread> threads;
        std::atomic<uint> num_ready = 0;
        for (DeadThread& thread : dead) {
            threads.emplace_back([&] {
                TlaUser user = test.mortal_user();
                EXPECT_NE(user.view.tla, nullptr);
                thread = {user.view.tla, size ? user.allocate(size) : nullptr, size};
                for (num_ready++; num_ready != num_threads;) {
                    std::this_thread::yield();
                }
                if (retired) {
                    test.registry.retire(user.view.tla);
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        return dead;
    }

    void free_memory(TestAllocator& test, const DeadThread& dead) {
        TlaMemoryView{test.view.allocator, nullptr}.deallocate(dead.ptr, dead.size, 16);
    }

    void expect_nothing_left(TestAllocator& test) {
        AllocatorStats stats = test.stats();
        EXPECT_EQ(used_chunks(stats), 0u);
        EXPECT_EQ(occupied_tlas(stats), 0u);
    }
}

INSTANTIATE_TEST_SUITE_P(HeapSharing, TlaRegistry, testing::Values(HeapSharing::Private, HeapSharing::Shared));
INSTANTIATE_TEST_SUITE_P(HeapSharing, SharedTlaRegistry, testing::Values(HeapSharing::Shared));

TEST_P(TlaRegistry, AcquireNew) {
    TestAllocator test{options()};
    std::set<ThreadLocalAllocator*> tlas;
    for (uint32 i = 0; i < 64; i++) {
        TlaUser user = test.user();
        tlas.insert(user.view.tla);
        EXPECT_EQ(user.view.tla->id, i);
        EXPECT_EQ(user.tla().state(), TlaState::Alive);
        EXPECT_FALSE(user.tla().busy());
        EXPECT_TRUE(user.tla().empty());
        EXPECT_EQ(user.tla().lock().try_lock(), RobustLockStatus::Busy);
    }
    EXPECT_EQ(tlas.size(), 64u);
    EXPECT_EQ(test.stats().tlas.alive, 64u);
    EXPECT_EQ(test.registry.acquire(), nullptr);
    test.cleanup_all();
    EXPECT_EQ(test.registry.acquire(), nullptr);
    EXPECT_EQ(test.stats().tlas.alive, 64u);
}

// Slots of dead threads are reused, whether the threads were retired or not.
TEST_P(TlaRegistry, SlotsAreReused) {
    TestAllocator test{options()};
    for (uint i = 0; i < 500; i++) {
        run_thread([&] {
            TlaUser user = test.mortal_user();
            ASSERT_NE(user.view.tla, nullptr);
            void* ptr = user.allocate(100);
            ASSERT_NE(ptr, nullptr);
            user.deallocate(ptr, 100);
            if (i % 3) {
                test.registry.retire(user.view.tla);
            }
        });
    }
    test.cleanup_all();
    expect_nothing_left(test);
    EXPECT_LT(test.view.tlas().used_bound(), 10u);
}

TEST_P(TlaRegistry, RetiredThreadContinuesToUseTla) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    void* ptr = user.allocate(100);
    void* idle = user.allocate(max_chunk);
    user.deallocate(idle, max_chunk);
    for (uint i = 0; i < 3; i++) {
        test.registry.retire(user.view.tla);
        EXPECT_EQ(user.tla().state(), TlaState::Dying);
        EXPECT_EQ(user.view.stats().memory.cached_chunks.count, 0u);
        EXPECT_EQ(used_chunks(test.stats()), 1u) << "idle memory is not released";
        test.cleanup_all();
        run_thread([&] { test.cleanup_all(); });
        EXPECT_EQ(user.tla().state(), TlaState::Dying);
        user.deallocate(ptr, 100);
        ptr = user.allocate(100);
        ASSERT_NE(ptr, nullptr);
    }
    EXPECT_NE(test.user().view.tla, user.view.tla);
    EXPECT_EQ(test.stats().tlas.dying, 1u);
    user.deallocate(ptr, 100);
}

TEST_P(TlaRegistry, EmptyTlaOfDeadThreadIsFreed) {
    for (bool retired : {true, false}) {
        TestAllocator test{options()};
        DeadThread dead = run_dead_thread(test, 0, retired);
        EXPECT_EQ(dead.state(), retired ? TlaState::Dying : TlaState::Alive);
        test.cleanup_all();
        EXPECT_EQ(dead.state(), TlaState::Free);
        expect_nothing_left(test);
        EXPECT_EQ(test.user().view.tla, dead.tla);
    }
}

TEST_P(TlaRegistry, DeadTlaIsCleanedWhenItsMemoryIsFreed) {
    for (bool retired : {true, false}) {
        TestAllocator test{options()};
        DeadThread dead = run_dead_thread(test, 1000, retired);
        test.cleanup_all();
        EXPECT_EQ(dead.state(), TlaState::Dead);
        EXPECT_EQ(test.stats().tlas.dead, 1u);
        EXPECT_EQ(used_chunks(test.stats()), 1u);

        free_memory(test, dead);
        test.cleanup_all();
        EXPECT_EQ(dead.state(), TlaState::Free);
        expect_nothing_left(test);
    }
}

TEST_P(TlaRegistry, Adoption) {
    for (bool retired : {true, false}) {
        TestAllocator test{options()};
        DeadThread dead = run_dead_thread(test, 1000, retired);
        TlaUser user = test.user();
        ASSERT_EQ(user.view.tla, dead.tla);
        EXPECT_EQ(user.tla().state(), TlaState::Alive);
        ThreadStats stats = user.view.stats();
        EXPECT_EQ(stats.operations.allocated.count, 0u);
        EXPECT_EQ(stats.memory.chunks[0].count, 1u);
        // the memory belongs to the new owner
        user.deallocate(dead.ptr, dead.size);
        stats = user.view.stats();
        EXPECT_EQ(stats.operations.freed.count, 1u);
        EXPECT_EQ(stats.operations.freed_remotely.count, 0u);
        user.release_idle();
        EXPECT_TRUE(user.tla().empty());
    }
}

// Threads died without retire, new ones find their tlas when there are no other slots.
TEST_P(TlaRegistry, OrphansAreFoundWhenSlotsAreExhausted) {
    TestAllocator test{options()};
    run_dead_threads(test, 64, 0, false);
    for (uint i = 0; i < 64; i++) {
        test.user();
    }
    EXPECT_EQ(test.registry.acquire(), nullptr);
}

TEST_P(TlaRegistry, CorruptedTlaIsNotTouched) {
    for (bool retired : {true, false}) {
        TestAllocator test{options()};
        ThreadLocalAllocator* tla{};
        void* ptr{};
        run_thread([&] {
            TlaUser user = test.mortal_user();
            tla = user.view.tla;
            ptr = user.allocate(100);
            if (retired) {
                test.registry.retire(tla);
            }
            // death in the middle of an operation
            ThreadLocalAllocatorView{tla}.set_busy(true);
            tsan_release(&tla->lock);
        });
        TlaUser user = test.user();
        EXPECT_NE(user.view.tla, tla);
        test.cleanup_all();
        ThreadLocalAllocatorView view{tla};
        EXPECT_EQ(view.state(), TlaState::Corrupted);
        EXPECT_EQ(test.stats().tlas.corrupted, 1u);

        // its memory may still be freed, it is not given back
        user.deallocate(ptr, 100);
        test.cleanup_all();
        EXPECT_EQ(view.state(), TlaState::Corrupted);
        EXPECT_EQ(used_chunks(test.stats()), 1u);
        for (uint i = 0; i < 62; i++) {
            EXPECT_NE(test.user().view.tla, tla);
        }
        EXPECT_EQ(test.registry.acquire(), nullptr);
    }
}

// Elements that the graveyard has lost because of a killed process are found by the inspection of slots.
TEST_P(TlaRegistry, LostElementsOfGraveyardAreFound) {
    TestAllocator test{options()};
    GraveyardView graveyard = test.view.graveyard();
    for (uint round = 0; round < 3; round++) {
        std::vector<DeadThread> dead = run_dead_threads(test, 40, 100, true);
        // later nothing is put there: the tlas are still marked as linked
        EXPECT_EQ(graveyard.snatch_dying() != nullptr, round == 0);
        test.cleanup_all();
        EXPECT_EQ(test.stats().tlas.dead, 40u);
        while (graveyard.take_dead(0)) {}

        for (const DeadThread& thread : dead) {
            free_memory(test, thread);
        }
        test.cleanup_all();
        expect_nothing_left(test);
    }
}

// Lost element that is still marked as linked goes through the whole life again.
TEST_P(TlaRegistry, LostTlaIsUsedAgain) {
    TestAllocator test{options()};
    DeadThread dead = run_dead_thread(test, 100, true);
    ASSERT_NE(test.view.graveyard().snatch_dying(), nullptr);
    for (uint i = 0; i < 5; i++) {
        ThreadLocalAllocator* tla{};
        run_thread([&] {
            TlaUser user = test.mortal_user();
            tla = user.view.tla;
            user.deallocate(dead.ptr, dead.size);
            dead.ptr = user.allocate(dead.size);
            test.registry.retire(tla);
        });
        ASSERT_EQ(tla, dead.tla);
        ASSERT_EQ(dead.state(), TlaState::Dying);
    }
    test.cleanup_all();
    EXPECT_EQ(dead.state(), TlaState::Dead);
}

// Dead tlas with memory that lives long do not hide the others.
TEST_P(TlaRegistry, EveryDeadTlaIsCleaned) {
    TestAllocator test{options()};
    std::vector<DeadThread> dead = run_dead_threads(test, 60, 100, true);
    test.cleanup_all();
    EXPECT_EQ(test.stats().tlas.dead, 60u);
    for (uint i = 0; i < dead.size(); i++) {
        free_memory(test, dead[i]);
        test.cleanup_all();
        ASSERT_EQ(dead[i].state(), TlaState::Free);
        ASSERT_EQ(test.stats().tlas.dead, 59u - i);
    }
    expect_nothing_left(test);
}

TEST_P(TlaRegistry, Maintenance) {
    AllocatorOptions options = TlaRegistry::options();
    options.reclaim = {.retired_period = 10, .dead_period = 25, .max_arenas_per_reclaim = 1};
    TestAllocator test{options};
    TlaUser user = test.user();
    std::vector<void*> chunks{user.allocate(max_chunk), user.allocate(max_chunk), user.allocate(max_chunk)};
    for (void* ptr : chunks) {
        ASSERT_NE(ptr, nullptr);
        TlaMemoryView{test.view.allocator, nullptr}.deallocate(ptr, max_chunk, 16);
    }
    DeadThread dead = run_dead_thread(test, 0, true);

    // three operations are already done
    for (uint i = 4; i <= 30; i++) {
        (void)user.allocate(max_chunk + 1); // does nothing
        ASSERT_EQ(user.view.stats().operations.reclaimed.count, i / 10) << i;
        ASSERT_EQ(dead.state(), i < 25 ? TlaState::Dying : TlaState::Free) << i;
    }
}

TEST_P(SharedTlaRegistry, ForkedChildUsesTheSameAllocator) {
    TestAllocator test{options()};
    TlaUser parent = test.user();
    auto* message = (char*)parent.allocate(100);
    ASSERT_NE(message, nullptr);
    message[0] = 1;
    ThreadLocalAllocator* child_tla{};
    void** child_ptr = (void**)parent.allocate(2 * sizeof(void*));
    EXPECT_TRUE(run_child([&] {
        TlaUser child = test.mortal_user();
        if (!child.view.tla || child.view.tla == parent.view.tla || message[0] != 1) {
            return false;
        }
        child.deallocate(message, 100);
        child_ptr[0] = child.allocate(100);
        child_ptr[1] = child.view.tla;
        return child_ptr[0] != nullptr;
    }));
    child_tla = (ThreadLocalAllocator*)child_ptr[1];
    void* ptr = child_ptr[0];

    // the parent gets its memory back, the tla of the child is found although it was not retired
    EXPECT_EQ(parent.reclaim(), 1u);
    parent.deallocate(child_ptr, 2 * sizeof(void*));
    parent.release_idle();
    EXPECT_TRUE(parent.tla().empty());
    test.cleanup_all();
    EXPECT_EQ(ThreadLocalAllocatorView{child_tla}.state(), TlaState::Dead);
    parent.deallocate(ptr, 100);
    test.cleanup_all();
    EXPECT_EQ(ThreadLocalAllocatorView{child_tla}.state(), TlaState::Free);
    EXPECT_EQ(used_chunks(test.stats()), 0u);
}
