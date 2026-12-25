// The whole allocator under load: threads and processes that come and go, free memory of each other and get killed.

#include <atomic>
#include <csignal>
#include <cstring>
#include <latch>
#include <new>
#include <ostream>
#include <random>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "common/allocators.hpp"
#include "common/processes.hpp"
#include "common/threads.hpp"

using namespace cuw4;

namespace {
    enum class SlotState : uint32 { Empty, Locked, Full };

    struct LiveSlot {
        SlotState state{}; // atomic, the rest belongs to whoever has locked the slot
        uint32 pattern{};
        void* ptr{};
        uint64 size{};
        uint64 alignment{};
    };

    // Live allocations of all threads and processes, any of them may free any allocation.
    struct LiveTable {
        static constexpr uint32 num_slots = 512;

        LiveSlot slots[num_slots]{};
        uint32 stop{}; // atomic
    };

    uint64 random_size(std::minstd_rand& random) {
        uint32 kind = random() % 64;
        return random() % (uint64{1} << (kind ? kind % 13 : 19));
    }

    // asan of this process does not know that the memory was allocated by another one
    void expose_memory(const LiveSlot& slot) {
        unpoison_memory(slot.ptr, slot.size);
    }

    // Only a part of a big allocation is touched.
    uint64 content_size(const LiveSlot& slot) {
        return slot.size < 256 ? slot.size : 256;
    }

    bool check_content(const LiveSlot& slot) {
        expose_memory(slot);
        auto* data = (const uint8*)slot.ptr;
        for (uint64 i = 0; i < content_size(slot); i++) {
            if (data[i] != (uint8)slot.pattern || data[slot.size - 1 - i] != (uint8)slot.pattern) {
                return false;
            }
        }
        return true;
    }

    void fill_content(const LiveSlot& slot) {
        std::memset(slot.ptr, (uint8)slot.pattern, content_size(slot));
        std::memset((char*)slot.ptr + slot.size - content_size(slot), (uint8)slot.pattern, content_size(slot));
    }

    // Frees what is in a random slot or allocates if it is empty. Returns false if the memory is corrupted.
    bool random_operation(TlaUser& user, LiveTable& table, std::minstd_rand& random) {
        LiveSlot& slot = table.slots[random() % LiveTable::num_slots];
        std::atomic_ref state{slot.state};
        SlotState old_state = state.load(std::memory_order_relaxed);
        if (old_state == SlotState::Locked
            || !state.compare_exchange_strong(old_state, SlotState::Locked, std::memory_order_acquire)) {
            return true;
        }
        if (old_state == SlotState::Full) {
            bool valid = check_content(slot);
            user.deallocate(slot.ptr, slot.size, slot.alignment);
            state.store(SlotState::Empty, std::memory_order_release);
            return valid;
        }
        slot.size = random_size(random);
        slot.alignment = uint64{1} << (random() % 4 ? 4 : random() % 13);
        slot.pattern = random();
        slot.ptr = user.allocate(slot.size, slot.alignment, (ArenaCategory)(random() % 16 ? random() % 3 : 3));
        if (slot.ptr) {
            fill_content(slot);
        }
        state.store(slot.ptr ? SlotState::Full : SlotState::Empty, std::memory_order_release);
        return true;
    }

    // Life of a thread: it gets a tla, works and dies, sometimes without retirement.
    bool live_and_die(Allocator* allocator, LiveTable& table, uint32 seed, uint32 num_ops) {
        TlaRegistryView registry{allocator};
        std::minstd_rand random{seed};
        TlaUser user{{allocator, registry.acquire()}};
        if (!user.view.tla) {
            return true;
        }
        bool valid = true;
        for (uint32 i = 0; i < num_ops && valid; i++) {
            valid = random_operation(user, table, random);
        }
        if (random() % 4) {
            registry.retire(user.view.tla);
            for (uint32 i = 0; i < 10 && valid; i++) {
                valid = random_operation(user, table, random);
            }
        }
        return valid;
    }

    // Frees everything that is left in the table, returns the number of slots whose owner was killed.
    uint32 drain(TlaUser user, LiveTable& table) {
        uint32 num_locked = 0;
        for (LiveSlot& slot : table.slots) {
            if (slot.state == SlotState::Full) {
                EXPECT_TRUE(check_content(slot)) << "memory is corrupted";
                user.deallocate(slot.ptr, slot.size, slot.alignment);
            }
            num_locked += slot.state == SlotState::Locked;
            slot = {};
        }
        return num_locked;
    }

    struct StressConfig {
        HeapSharing sharing;
        bool diagnostics;
    };

    void PrintTo(const StressConfig& config, std::ostream* out) {
        *out << (config.sharing == HeapSharing::Private ? "private" : "shared") << (config.diagnostics ? "_diagnostics" : "");
    }

    AllocatorOptions stress_options(const StressConfig& config) {
        AllocatorOptions options = small_options(config.sharing);
        options.allocator.max_threads = 256;
        options.rca.region_size_log2 = 26;
        return config.diagnostics ? with_diagnostics(options) : options;
    }

    // table in shared memory
    struct SharedTable {
        SharedTable() : range{vmem_reserve(sizeof(LiveTable), alignof(LiveTable), HeapSharing::Shared)} {
            table = new (range.ptr) LiveTable{};
        }

        SharedTable(const SharedTable&) = delete;

        ~SharedTable() {
            vmem_release(range);
        }

        VMemRange range;
        LiveTable* table;
    };

    // tsan sees only the synchronization inside of its process. If threads of one process are synchronized through another one it reports
    // a race that does not exist, so there is only one thread at a time then. Tests with threads cover the same operations.
    constexpr uint num_process_threads = conf_tsan_enabled ? 1 : 2;

    // One of the processes: its threads come and go until they are told to stop.
    bool run_process(Allocator* allocator, LiveTable& table, uint32 seed) {
        alarm(60); // do not outlive the test if it fails
        std::atomic<bool> valid = true;
        run_threads(num_process_threads, [&](uint thread) {
            std::minstd_rand random{seed * 2 + thread};
            while (valid && !std::atomic_ref{table.stop}.load(std::memory_order_relaxed)) {
                uint32 num_ops = 1 + random() % 1000;
                uint32 thread_seed = random();
                std::thread{[&] {
                    if (!live_and_die(allocator, table, thread_seed, num_ops)) {
                        valid = false;
                    }
                }}.join();
            }
        });
        return valid;
    }

    struct AllocatorStress : testing::TestWithParam<StressConfig> {};
    struct SharedAllocatorStress : testing::TestWithParam<StressConfig> {};
}

INSTANTIATE_TEST_SUITE_P(Config, AllocatorStress, testing::Values(
    StressConfig{HeapSharing::Private, false}, StressConfig{HeapSharing::Private, true},
    StressConfig{HeapSharing::Shared, false}, StressConfig{HeapSharing::Shared, true}
));
INSTANTIATE_TEST_SUITE_P(Config, SharedAllocatorStress, testing::Values(
    StressConfig{HeapSharing::Shared, false}, StressConfig{HeapSharing::Shared, true}
));

TEST_P(AllocatorStress, ThreadsComeAndGo) {
    constexpr uint num_threads = 12;
    TestAllocator test{stress_options(GetParam())};
    LiveTable table;
    run_threads(num_threads, [&](uint thread) {
        for (uint32 i = 0; i < 100; i++) {
            std::thread{[&] {
                EXPECT_TRUE(live_and_die(test.view.allocator, table, thread * 1000 + i, 1000)) << "memory is corrupted";
            }}.join();
        }
    });

    std::thread{[&] { EXPECT_EQ(drain(test.mortal_user(), table), 0u); }}.join();
    test.cleanup_all();
    AllocatorStats stats = test.stats();
    EXPECT_EQ(used_chunks(stats), 0u) << "chunks are lost";
    EXPECT_EQ(occupied_tlas(stats), 0u) << "tlas are lost";
    EXPECT_LE(stats.tlas.free, 100u) << "tlas are not reused";
}

// Threads live for a long time and mostly free memory of each other.
TEST_P(AllocatorStress, RemoteFrees) {
    constexpr uint num_threads = 8;
    TestAllocator test{stress_options(GetParam())};
    LiveTable table;
    std::atomic<uint64> allocated = 0;
    std::atomic<uint64> freed = 0;
    std::latch finish{num_threads};
    run_threads(num_threads, [&](uint thread) {
        std::minstd_rand random{thread + 1};
        TlaUser user = test.mortal_user();
        for (uint32 i = 0; i < 200000; i++) {
            ASSERT_TRUE(random_operation(user, table, random)) << "memory is corrupted";
        }
        finish.arrive_and_wait();
        if (thread == 0) {
            drain(user, table);
        }
        ThreadOperationStats stats = user.view.stats().operations;
        allocated += stats.allocated.bytes;
        freed += stats.freed.bytes + stats.freed_remotely.bytes;
    });
    EXPECT_EQ(allocated, freed);
    test.cleanup_all();
    EXPECT_EQ(used_chunks(test.stats()), 0u) << "chunks are lost";
    EXPECT_EQ(occupied_tlas(test.stats()), 0u) << "tlas are lost";
}

// Statistics may be read at any time.
TEST_P(AllocatorStress, StatsWhileInUse) {
    TestAllocator test{stress_options(GetParam())};
    LiveTable table;
    std::atomic<uint> num_running = 4;
    run_threads(5, [&](uint thread) {
        if (thread < 4) {
            for (uint32 i = 0; i < 50; i++) {
                std::thread{[&] { EXPECT_TRUE(live_and_die(test.view.allocator, table, thread * 1000 + i, 500)); }}.join();
            }
            num_running--;
            return;
        }
        while (num_running) {
            AllocatorStats stats = test.stats();
            ASSERT_LE(occupied_tlas(stats) + stats.tlas.free, 256u);
            ASSERT_EQ(stats.tlas.corrupted, 0u);
        }
    });
}

TEST_P(SharedAllocatorStress, ProcessesComeAndGo) {
    constexpr uint num_processes = 4;
    TestAllocator test{stress_options(GetParam())};
    SharedTable shared;
    for (uint32 round = 0; round < 5; round++) {
        shared.table->stop = 0;
        pid_t children[num_processes];
        for (uint32 i = 0; i < num_processes; i++) {
            children[i] = start_child([&] { return run_process(test.view.allocator, *shared.table, round * 100 + i); });
        }
        usleep(200000);
        std::atomic_ref{shared.table->stop}.store(1, std::memory_order_relaxed);
        for (pid_t child : children) {
            ASSERT_TRUE(wait_child(child)) << "memory is corrupted";
        }
    }
    std::thread{[&] { EXPECT_EQ(drain(test.mortal_user(), *shared.table), 0u); }}.join();
    test.cleanup_all();
    AllocatorStats stats = test.stats();
    EXPECT_EQ(used_chunks(stats), 0u) << "chunks are lost";
    EXPECT_EQ(occupied_tlas(stats), 0u) << "tlas are lost";
}

// Processes are killed at a random moment. Only tlas they were working with may be lost.
TEST_P(SharedAllocatorStress, KilledProcesses) {
    constexpr uint min_rounds = 60;
    constexpr uint max_rounds = 600;
    constexpr uint num_processes = 4;
    constexpr uint num_killed_threads = num_processes * num_process_threads;
    std::minstd_rand random{42};
    uint64 num_corrupted = 0;
    // whether a process is killed in the middle of an operation depends on the scheduler, it has to happen at least once
    for (uint32 round = 0; round < min_rounds || (!num_corrupted && round < max_rounds); round++) {
        TestAllocator test{stress_options(GetParam())};
        SharedTable shared;
        pid_t children[num_processes];
        for (uint32 i = 0; i < num_processes; i++) {
            children[i] = start_child([&] { return run_process(test.view.allocator, *shared.table, round * 100 + i); });
            ASSERT_GT(children[i], 0);
        }
        usleep(2000 + random() % 20000);
        for (pid_t child : children) {
            kill(child, SIGKILL);
        }
        for (pid_t child : children) {
            int status = 0;
            ASSERT_EQ(waitpid(child, &status, 0), child);
            ASSERT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) << "memory is corrupted";
        }

        uint32 num_lost = 0;
        std::thread{[&] { num_lost = drain(test.mortal_user(), *shared.table); }}.join();
        test.cleanup_all();
        AllocatorStats stats = test.stats();
        num_corrupted += stats.tlas.corrupted;
        ASSERT_LE(num_lost, num_killed_threads);
        // a thread was killed either in its own tla or while it was cleaning another one
        ASSERT_LE(stats.tlas.corrupted, 2 * num_killed_threads);
        ASSERT_EQ(stats.tlas.alive + stats.tlas.dying, 0u);
        // an allocation or a free that was interrupted keeps the tla of the memory
        ASSERT_LE(stats.tlas.dead, num_lost);
        if (occupied_tlas(stats) == 0) {
            ASSERT_LE(used_chunks(stats), num_killed_threads);
        }

        // the allocator still works
        *shared.table = {};
        const uint64 num_occupied = occupied_tlas(stats);
        run_threads(4, [&](uint thread) {
            for (uint32 i = 0; i < 3; i++) {
                std::thread{[&] {
                    EXPECT_TRUE(live_and_die(test.view.allocator, *shared.table, thread * 10 + i, 300)) << "memory is corrupted";
                }}.join();
            }
        });
        std::thread{[&] { EXPECT_EQ(drain(test.mortal_user(), *shared.table), 0u); }}.join();
        test.cleanup_all();
        ASSERT_LE(occupied_tlas(test.stats()), num_occupied);
    }
    EXPECT_GT(num_corrupted, 0u) << "nothing was killed in the middle of an operation";
}
