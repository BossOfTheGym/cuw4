#include "cuw4/alloc/tla_registry.hpp"

#include <atomic>
#include <barrier>
#include <chrono>
#include <csignal>
#include <latch>
#include <random>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "common/allocators.hpp"
#include "common/checks.hpp"
#include "common/heap_sharing.hpp"
#include "common/processes.hpp"
#include "common/threads.hpp"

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
        EXPECT_EQ(user.view.stats().memory.cached_chunks[0].count, 0u);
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

// A dying tla is found right after the death of its thread, there is no need to wait until its slot is inspected.
TEST_P(TlaRegistry, DyingTlaIsCheckedUntilThreadIsDead) {
    TestAllocator test{options()};
    for (uint i = 0; i < 20; i++) {
        test.user();
    }
    ThreadLocalAllocator* tla{};
    std::latch retired{2};
    std::latch checked{2};
    std::thread thread{[&] {
        tla = test.mortal_user().view.tla;
        test.registry.retire(tla);
        retired.arrive_and_wait();
        checked.arrive_and_wait();
    }};
    retired.arrive_and_wait();
    for (uint i = 0; i < 3; i++) {
        test.registry.cleanup();
    }
    checked.arrive_and_wait();
    thread.join();
    ASSERT_EQ(ThreadLocalAllocatorView{tla}.state(), TlaState::Dying);
    ASSERT_NE(test.view.allocator->orphan_hint % test.view.tlas().used_bound(), tla->id);
    test.registry.cleanup();
    EXPECT_EQ(ThreadLocalAllocatorView{tla}.state(), TlaState::Free);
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

namespace {
    AllocatorOptions options_for_postponed_rest(HeapSharing sharing) {
        AllocatorOptions options = with_diagnostics(small_options(sharing));
        // maintenance does not interfere, a pool has several segments
        options.reclaim.retired_period = 1000000;
        options.reclaim.dead_period = 1000000;
        options.rca.min_chunk_size_log2 = 16;
        return options;
    }

    constexpr uint64 num_retired = 60; // three times the limit of a reclaim

    // Allocates from one segment pool, everything is retired and only a part of it is reclaimed.
    void leave_postponed_rest(TestAllocator& test, TlaUser& user) {
        std::vector<std::pair<void*, uint64>> allocated;
        for (uint64 i = 0; i < num_retired; i++) {
            const uint64 size = i % 3 ? 100 : 1000;
            allocated.push_back({user.allocate(size), size});
        }
        for (auto [ptr, size] : allocated) {
            TlaMemoryView{test.view.allocator, nullptr}.deallocate(ptr, size, 16);
        }
        CUW4_CHECK(user.view.stats().memory.chunks[0].count == 1, "there must be one segment pool");
        (void)user.reclaim(1, 7);
        CUW4_CHECK(user.view.stats().memory.postponed_arenas == 1, "nothing is postponed");
        auto* pool = (SegmentPool*)user.view.tla->postponed.head;
        CUW4_CHECK(pool->postponed && pool->chunk.retired.retired(), "nothing is postponed");
    }

    // The owner is dead, the rest must not be lost with it.
    void expect_rest_is_reclaimed(TestAllocator& test, ThreadLocalAllocator* dead, bool adopt) {
        if (adopt) {
            TlaUser heir = test.user();
            ASSERT_EQ(heir.view.tla, dead);
            EXPECT_EQ(heir.view.stats().memory.postponed_arenas, 1u);
            EXPECT_EQ(heir.reclaim(4, 20), 1u);
            EXPECT_EQ(heir.view.stats().memory.postponed_arenas, 1u);
            EXPECT_EQ(heir.reclaim(), 1u);
            EXPECT_EQ(heir.view.stats().memory.postponed_arenas, 0u);
            heir.release_idle();
            EXPECT_TRUE(heir.tla().empty());
            EXPECT_EQ(used_chunks(test.stats()), 0u);
        } else {
            // every cleanup continues where the previous one has stopped
            test.cleanup_all();
            expect_nothing_left(test);
        }
    }
}

TEST_P(TlaRegistry, DeathOfThreadWithPostponedRest) {
    for (bool adopt : {false, true}) {
        TestAllocator test{options_for_postponed_rest(GetParam())};
        ThreadLocalAllocator* dead = nullptr;
        run_thread([&] {
            TlaUser user = test.mortal_user();
            dead = user.view.tla;
            leave_postponed_rest(test, user);
        });
        if (adopt) {
            // does one part and leaves the rest to the heir
            test.registry.cleanup();
            ASSERT_EQ(ThreadLocalAllocatorView{dead}.state(), TlaState::Dead);
        }
        expect_rest_is_reclaimed(test, dead, adopt);
    }
}

TEST_P(TlaRegistry, RetireAndFullCleanupLeaveNoRest) {
    for (bool retired : {true, false}) {
        TestAllocator test{options_for_postponed_rest(GetParam())};
        run_thread([&] {
            TlaUser user = test.mortal_user();
            leave_postponed_rest(test, user);
            if (retired) {
                test.registry.retire(user.view.tla);
                EXPECT_TRUE(user.tla().empty());
            }
        });
        if (!retired) {
            test.registry.cleanup_all();
            expect_nothing_left(test);
        }
    }
}

// The same for a process. What it has reclaimed and what it has left is in memory that the survivor has never seen.
TEST_P(SharedTlaRegistry, DeathOfProcessWithPostponedRest) {
    for (bool adopt : {false, true}) {
        TestAllocator test{options_for_postponed_rest(GetParam())};
        const pid_t child = start_child([&] {
            TlaUser user = test.mortal_user();
            leave_postponed_rest(test, user);
            raise(SIGKILL);
            return false;
        });
        int status = 0;
        ASSERT_EQ(waitpid(child, &status, 0), child);
        ASSERT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        auto* dead = (ThreadLocalAllocator*)test.view.tlas().slot(0);
        if (adopt) {
            // does one part and leaves the rest to the heir
            test.registry.cleanup();
            ASSERT_EQ(ThreadLocalAllocatorView{dead}.state(), TlaState::Dead);
        }
        expect_rest_is_reclaimed(test, dead, adopt);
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

// The last slot belongs to a dead thread, but somebody else works with it. This is not a reason to fail.
TEST_P(TlaRegistry, AcquireWaitsForVisitors) {
    AllocatorOptions options = TlaRegistry::options();
    options.allocator.max_threads = 2;
    for (bool has_memory : {false, true}) {
        TestAllocator test{options};
        DeadThread dead = run_dead_thread(test, has_memory ? 100 : 0, true);
        TlaUser user = test.user();
        // it has adopted the first one, now the second one dies
        ASSERT_EQ(user.view.tla, dead.tla);
        dead = run_dead_thread(test, has_memory ? 100 : 0, true);
        ASSERT_TRUE(test.registry.claim_(dead.tla));

        std::latch started{1};
        std::thread waiter{[&] {
            started.count_down();
            EXPECT_EQ(test.registry.acquire(), dead.tla);
        }};
        started.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        test.registry.clean_(dead.tla, {});
        waiter.join();
    }
}

// Ids of threads are reused: whoever works with the tla of a dead thread may have the same id as that thread.
TEST_P(TlaRegistry, VisitorIsNotTakenForDeadOwner) {
    AllocatorOptions options = TlaRegistry::options();
    options.allocator.max_threads = 1;
    for (bool retired : {false, true}) {
        for (bool acquire : {false, true}) {
            TestAllocator test{options};
            DeadThread dead = run_dead_thread(test, 0, retired);
            std::atomic_ref{dead.tla->owner}.store((uint32)gettid());
            ASSERT_TRUE(test.registry.claim_(dead.tla));

            std::latch started{1};
            std::thread waiter{[&] {
                started.count_down();
                if (acquire) {
                    EXPECT_EQ(test.registry.acquire(), dead.tla);
                } else {
                    test.registry.cleanup_all();
                    EXPECT_EQ(dead.state(), TlaState::Free);
                }
            }};
            started.wait();
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
            test.registry.clean_(dead.tla, {});
            waiter.join();
        }
    }
}

// The limit of a single cleaning does not matter when all memory is needed.
TEST_P(TlaRegistry, CleanupAll) {
    AllocatorOptions options = TlaRegistry::options();
    options.reclaim.max_arenas_per_reclaim = 1;
    TestAllocator test{options};
    std::vector<void*> ptrs;
    for (uint i = 0; i < 3; i++) {
        run_thread([&] {
            TlaUser user = test.mortal_user();
            for (uint j = 0; j < 2; j++) {
                ptrs.push_back(user.allocate(max_chunk));
            }
        });
    }
    for (void* ptr : ptrs) {
        ASSERT_NE(ptr, nullptr);
        TlaMemoryView{test.view.allocator, nullptr}.deallocate(ptr, max_chunk, 16);
    }
    test.registry.cleanup_all();
    expect_nothing_left(test);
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
    options.reclaim = {.retired_period = 10, .dead_period = 25, .max_arenas_per_reclaim = 1, .max_allocations_per_reclaim = 1};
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

TEST_P(TlaRegistry, MaintenancePeriods) {
    for (auto [retired_period, dead_period] : {std::pair{3, 5}, {5, 3}, {4, 4}, {2, 6}, {1, 7}, {7, 1}}) {
        AllocatorOptions options = TlaRegistry::options();
        options.reclaim.retired_period = retired_period;
        options.reclaim.dead_period = dead_period;
        TestAllocator test{options};
        TlaUser user = test.user();
        std::atomic_ref num_cleanups{test.view.allocator->graveyard_hint};
        uint32 num_cleanups_before = num_cleanups;

        // the arena does not run out of space, so nothing except maintenance reclaims memory
        for (uint64 i = 1; i <= 100; i++) {
            void* ptr = user.allocate(16);
            ASSERT_NE(ptr, nullptr);
            ASSERT_EQ(num_cleanups - num_cleanups_before, i / dead_period) << retired_period << " " << dead_period;
            // what was freed before the last attempt to reclaim
            uint64 expected = i < (uint64)retired_period ? 0 : i / retired_period * retired_period - 1;
            ASSERT_EQ(user.view.stats().operations.reclaimed.bytes, 32 * expected) << retired_period << " " << dead_period;
            TlaMemoryView{test.view.allocator, nullptr}.deallocate(ptr, 16, 16);
        }
    }
}

TEST(PrivateTlaRegistry, ForkedChildCreatesNewAllocator) {
    TestAllocator test{small_options()};
    TlaUser parent = test.user();
    auto* message = (char*)parent.allocate(100);
    ASSERT_NE(message, nullptr);
    message[0] = 1;
    EXPECT_TRUE(run_child([&] {
        AllocatorView view = AllocatorView::create(small_options(), test.view.allocator);
        TlaUser child{{view.allocator, TlaRegistryView{view.allocator}.acquire()}};
        bool valid = message[0] == 1;
        child.deallocate(message, 100);
        void* ptr = child.allocate(100);
        valid &= ptr && view.find_rca(ptr) && !test.view.find_rca(ptr);
        child.deallocate(ptr, 100);
        return valid && view.stats().abandoned_frees == 1;
    }));
    parent.deallocate(message, 100);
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

namespace {
    // Looks for dead tlas that the graveyard does not contain. Nobody may use the allocator meanwhile.
    bool graveyard_is_complete(const TestAllocator& test) {
        const Graveyard& graveyard = test.view.allocator->graveyard;
        std::set<const GraveyardEntry*> buried;
        auto add_list = [&](const GraveyardSlot& slot, bool single) {
            for (const GraveyardEntry* entry = slot.entry; entry; entry = single ? nullptr : entry->next) {
                buried.insert(entry);
            }
        };
        for (const GraveyardSlot& slot : graveyard.slots) {
            add_list(slot, true);
        }
        for (const GraveyardSlot* list : {&graveyard.incoming, &graveyard.outgoing, &graveyard.dying}) {
            add_list(*list, false);
        }
        for (uint32 i = 0; i < test.view.tlas().used_bound(); i++) {
            auto* tla = (ThreadLocalAllocator*)test.view.tlas().slot(i);
            if (ThreadLocalAllocatorView{tla}.state() == TlaState::Dead && !buried.contains(&tla->grave)) {
                return false;
            }
        }
        return true;
    }
}

// Threads take tlas and give them up at a high rate, others clean them meanwhile. A tla has one owner at a time.
TEST_P(TlaRegistry, OwnershipIsExclusive) {
    constexpr uint num_threads = 8;
    TestAllocator test{options()};
    std::vector<uint> owners(64);
    std::atomic<uint64> num_acquired = 0;
    uint num_incomplete = 0;
    std::barrier round_end{num_threads, [&]() noexcept { num_incomplete += !graveyard_is_complete(test); }};
    run_threads(num_threads, [&](uint thread) {
        std::minstd_rand random{thread + 1};
        std::vector<ThreadLocalAllocator*> owned;
        auto give_up = [&] {
            std::swap(owned[random() % owned.size()], owned.back());
            uint owner = std::exchange(owners[owned.back()->id], 0);
            // the same as death of the thread, but faster
            test.registry.bury_(owned.back());
            owned.pop_back();
            return owner == thread + 1;
        };
        for (uint i = 0; i < 400000; i++) {
            if (i % 100 == 0) {
                round_end.arrive_and_wait();
            }
            uint operation = random() % 4;
            if (operation == 0) {
                test.registry.cleanup();
            } else if (owned.empty() || (operation == 1 && owned.size() < 4)) {
                if (ThreadLocalAllocator* tla = test.registry.acquire()) {
                    EXPECT_EQ(std::exchange(owners[tla->id], thread + 1), 0u) << "tla has two owners";
                    owned.push_back(tla);
                    num_acquired++;
                }
            } else {
                EXPECT_TRUE(give_up()) << "tla has two owners";
            }
        }
        while (!owned.empty()) {
            EXPECT_TRUE(give_up()) << "tla has two owners";
        }
    });
    EXPECT_GT(num_acquired, 10000u);
    EXPECT_EQ(num_incomplete, 0u) << "dead tlas are missing in the graveyard";
    test.cleanup_all();
    expect_nothing_left(test);
    // all slots are in the pool
    for (uint i = 0; i < 64; i++) {
        test.user();
    }
    EXPECT_EQ(test.registry.acquire(), nullptr);
}
