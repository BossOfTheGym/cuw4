#include "cuw4/core/slot_pool.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <random>
#include <vector>

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <unistd.h>

#include "common/checks.hpp"
#include "common/heap_sharing.hpp"
#include "common/processes.hpp"
#include "common/threads.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/sys/vmem.hpp"

using namespace cuw4;

namespace {
    // Not atomic in tests with threads: tsan checks that ownership is exclusive and that the previous owner has published the
    // slot.
    struct Payload {
        uint64 owner{};
        uint64 num_owners{};
    };

    struct Pool {
        explicit Pool(HeapSharing sharing, uint64 capacity, uint64 slot_size = vmem_page_size())
            : meta{vmem_reserve(slots_offset + slot_pool_links_size(capacity), 1, sharing)},
              slots{vmem_reserve(slot_size * capacity, 1, sharing)} {
            EXPECT_TRUE(meta && slots && vmem_commit(meta.ptr, meta.size, sharing));
            config = {slot_size, capacity, sharing, slots.ptr, advance_ptr(meta.ptr, slots_offset)};
            view = SlotPoolView::create(Memory::from(meta.ptr, slots_offset), config);
            EXPECT_TRUE(view);
        }

        Pool(const Pool&) = delete;
        Pool& operator=(const Pool&) = delete;

        ~Pool() {
            vmem_release(meta);
            vmem_release(slots);
        }

        SlotPoolView* operator->() {
            return &view;
        }

        // the address the slot has, whether it is committed or not
        void* address(uint32 index) const {
            return advance_ptr(slots.ptr, index * config.slot_size);
        }

        static constexpr uint64 slots_offset = align(sizeof(SlotPool), conf_cacheline);

        VMemRange meta;
        VMemRange slots;
        SlotPoolConfig config;
        SlotPoolView view;
    };

    // Everything that can be allocated, sorted. Fails if something is allocated twice.
    std::vector<uint32> drain(Pool& pool) {
        std::vector<uint32> indices;
        while (void* slot = pool->allocate()) {
            indices.push_back(pool->index(slot));
            if (indices.size() > pool.config.capacity) {
                break;
            }
        }
        std::ranges::sort(indices);
        EXPECT_EQ(std::ranges::adjacent_find(indices), indices.end()) << "slot is duplicated";
        return indices;
    }

    struct SlotPoolTest : testing::TestWithParam<HeapSharing> {
        uint64 page = vmem_page_size();
    };

    using SlotPoolDeathTest = SlotPoolTest;
}

INSTANTIATE_TEST_SUITE_P(HeapSharing, SlotPoolTest, testing::Values(HeapSharing::Private, HeapSharing::Shared));
INSTANTIATE_TEST_SUITE_P(HeapSharing, SlotPoolDeathTest, testing::Values(HeapSharing::Private, HeapSharing::Shared));

TEST_P(SlotPoolTest, FreshSlots) {
    constexpr uint32 capacity = 5;
    Pool pool{GetParam(), capacity, page * 3};
    EXPECT_EQ(pool->used_bound(), 0u);
    for (uint32 i = 0; i < capacity; i++) {
        EXPECT_EQ(pool->slot(i), nullptr);
        auto* slot = (char*)pool->allocate();
        ASSERT_EQ(slot, pool.address(i));
        EXPECT_EQ(pool->index(slot), i);
        EXPECT_EQ(pool->slot(i), slot);
        EXPECT_EQ(pool->used_bound(), i + 1);
        // zeroed and writable as a whole
        EXPECT_EQ(std::count(slot, slot + page * 3, 0), (ptrdiff)page * 3);
        std::fill_n(slot, page * 3, (char)(i + 1));
    }
    EXPECT_EQ(pool->allocate(), nullptr);
    EXPECT_EQ(pool->used_bound(), capacity);
    EXPECT_EQ(pool->slot(capacity), nullptr);
    EXPECT_EQ(pool->slot(0xFFFFFFFF), nullptr);
}

TEST_P(SlotPoolTest, ReleasedSlotIsReusedAndKeepsContent) {
    Pool pool{GetParam(), 4};
    auto* a = (uint64*)pool->allocate();
    auto* b = (uint64*)pool->allocate();
    *a = 1;
    *b = 2;
    pool->deallocate(a);
    pool->deallocate(b);
    // still committed and readable
    EXPECT_EQ(pool->slot(0), a);
    EXPECT_EQ(*a, 1u);
    EXPECT_EQ(*b, 2u);
    // released slots go first
    EXPECT_EQ(pool->allocate(), b);
    EXPECT_EQ(pool->allocate(), a);
    EXPECT_EQ(pool->used_bound(), 2u);
    EXPECT_EQ(*a, 1u);
    EXPECT_EQ(*b, 2u);
    EXPECT_EQ(pool->allocate(), pool.address(2));
}

// another thread has got the index, but has not committed the slot yet
TEST_P(SlotPoolTest, SlotIsNotVisibleBeforeCommit) {
    Pool pool{GetParam(), 4};
    ASSERT_EQ(pool.view.pool->top++, 0u);
    EXPECT_EQ(pool->used_bound(), 1u);
    EXPECT_EQ(pool->slot(0), nullptr);
    EXPECT_EQ(pool->allocate(), pool.address(1));
    EXPECT_EQ(pool->slot(0), nullptr);
}

// Commit of shared memory cannot fail.
TEST(SlotPool, CommitFailureDoesNotLoseSlot) {
    Pool pool{HeapSharing::Private, 3};
    ASSERT_NE(pool->allocate(), nullptr);

    // a read-only file cannot become writable
    int fd = open("/dev/zero", O_RDONLY);
    ASSERT_GE(fd, 0);
    void* broken = pool.address(1);
    ASSERT_EQ(mmap(broken, pool.config.slot_size, PROT_NONE, MAP_SHARED | MAP_FIXED, fd, 0), broken);
    close(fd);
    for (uint i = 0; i < 3; i++) {
        EXPECT_EQ(pool->allocate(), nullptr);
        EXPECT_EQ(pool->slot(1), nullptr);
        EXPECT_EQ(pool->used_bound(), 2u);
    }

    // a released slot is available in spite of the broken one
    pool->deallocate(pool.address(0));
    EXPECT_EQ(pool->allocate(), pool.address(0));

    constexpr int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED;
    ASSERT_EQ(mmap(broken, pool.config.slot_size, PROT_NONE, flags, -1, 0), broken);
    EXPECT_EQ(pool->allocate(), broken);
    EXPECT_EQ(pool->slot(1), broken);
    *(uint64*)broken = 1;
    EXPECT_EQ(pool->allocate(), pool.address(2));
    EXPECT_EQ(pool->allocate(), nullptr);
}

TEST(SlotPool, InvalidConfig) {
    Pool pool{HeapSharing::Private, 2};
    uint64 page = vmem_page_size();
    SlotPool storage;
    auto create = [&](auto&& change) {
        SlotPoolConfig config = pool.config;
        change(config);
        return SlotPoolView::create(Memory::from(&storage), config);
    };
    testing::internal::CaptureStderr();
    EXPECT_FALSE(SlotPoolView::create({}, pool.config));
    EXPECT_FALSE(SlotPoolView::create(Memory::from(&storage, sizeof(SlotPool) - 1), pool.config));
    EXPECT_FALSE(create([](auto& config) { config.slot_size = 0; }));
    EXPECT_FALSE(create([&](auto& config) { config.slot_size = page + 16; }));
    EXPECT_FALSE(create([](auto& config) { config.capacity = 0; }));
    EXPECT_FALSE(create([](auto& config) { config.capacity = SlotPoolTraits::null_link; }));
    EXPECT_FALSE(create([](auto& config) { config.slots = nullptr; }));
    EXPECT_FALSE(create([](auto& config) { config.slots = advance_ptr(config.slots, 16); }));
    EXPECT_FALSE(create([](auto& config) { config.links = nullptr; }));
    EXPECT_FALSE(create([](auto& config) { config.links = advance_ptr(config.links, 1); }));
    testing::internal::GetCapturedStderr();
    EXPECT_TRUE(create([](auto&) {}));
}

TEST_P(SlotPoolDeathTest, InvalidPointers) {
    Pool pool{GetParam(), 2, page * 2};
    void* slot = pool->allocate();
    int local = 0;
    EXPECT_DEATH(pool->index(advance_ptr(slot, 16)), "not a slot of the pool");
    EXPECT_DEATH(pool->index(advance_ptr(slot, page)), "not a slot of the pool");
    EXPECT_DEATH(pool->index(advance_ptr(slot, -(ptrdiff)page * 2)), "not a slot of the pool");
    EXPECT_DEATH(pool->index(pool.address(2)), "not a slot of the pool");
    EXPECT_DEATH(pool->deallocate(nullptr), "not a slot of the pool");
    EXPECT_DEATH(pool->deallocate(&local), "not a slot of the pool");
    EXPECT_DEATH(pool->deallocate(pool.address(1)), "never been allocated");
}

TEST_P(SlotPoolTest, ThreadsStress) {
    constexpr uint num_threads = 8;
    constexpr uint num_ops = 200000;
    // less than threads want, so fresh slots, released slots and exhaustion are mixed
    constexpr uint32 capacity = 12;

    Pool pool{GetParam(), capacity};
    std::atomic<uint64> num_allocations = 0;
    run_threads(num_threads, [&](uint thread) {
        std::minstd_rand random{thread + 1};
        std::vector<Payload*> owned;
        uint64 allocations = 0;
        auto release_last = [&] {
            ASSERT_EQ(owned.back()->owner, thread + 1);
            owned.back()->owner = 0;
            pool->deallocate(owned.back());
            owned.pop_back();
        };
        for (uint i = 0; i < num_ops && !testing::Test::HasFatalFailure(); i++) {
            if (random() % 2) {
                if (auto* payload = (Payload*)pool->allocate()) {
                    ASSERT_EQ(payload->owner, 0u);
                    payload->owner = thread + 1;
                    payload->num_owners++;
                    owned.push_back(payload);
                    allocations++;
                }
            } else if (!owned.empty()) {
                release_last();
            }
            // committed slots are readable, whoever owns them
            uint32 index = random() % capacity;
            if (void* slot = pool->slot(index)) {
                ASSERT_LT(index, pool->used_bound());
                (void)std::atomic_ref{((uint64*)slot)[sizeof(Payload) / sizeof(uint64)]}.load(std::memory_order_relaxed);
            }
        }
        while (!owned.empty() && !testing::Test::HasFatalFailure()) {
            release_last();
        }
        num_allocations += allocations;
    });

    EXPECT_EQ(drain(pool).size(), capacity) << "slots are lost";
    uint64 num_owners = 0;
    for (uint32 i = 0; i < capacity; i++) {
        num_owners += ((Payload*)pool->slot(i))->num_owners;
    }
    EXPECT_EQ(num_owners, num_allocations);
}

namespace {
    // Allocates and releases slots, checks that nobody else owns them. Runs in several processes.
    bool churn(Pool& pool, uint64 id, uint64 num_ops) {
        std::minstd_rand random{(uint32)id};
        Payload* owned[4]{};
        for (uint64 i = 0; i < num_ops; i++) {
            Payload*& payload = owned[random() % 4];
            if (payload) {
                if (std::atomic_ref{payload->owner}.exchange(0) != id) {
                    return false;
                }
                pool->deallocate(payload);
                payload = nullptr;
            } else if ((payload = (Payload*)pool->allocate()) && std::atomic_ref{payload->owner}.exchange(id) != 0) {
                return false;
            }
        }
        for (Payload* payload : owned) {
            if (payload) {
                std::atomic_ref{payload->owner}.store(0);
                pool->deallocate(payload);
            }
        }
        return true;
    }
}

TEST(SlotPoolProcesses, SlotsAreShared) {
    constexpr uint num_processes = 6;
    constexpr uint32 capacity = 16;
    Pool pool{HeapSharing::Shared, capacity};
    pid_t children[num_processes];
    for (uint i = 0; i < num_processes; i++) {
        children[i] = start_child([&] { return churn(pool, i + 1, 300000); });
    }
    for (pid_t child : children) {
        EXPECT_TRUE(wait_child(child));
    }
    // committed by the children, visible here
    for (uint32 i = 0; i < pool->used_bound(); i++) {
        EXPECT_EQ(pool->slot(i), pool.address(i));
    }
    EXPECT_EQ(drain(pool).size(), capacity) << "slots are lost";
}

// A killed process loses the slots it owns and at most one more that it was allocating or releasing.
TEST(SlotPoolProcesses, KilledProcesses) {
    constexpr uint num_rounds = 100;
    constexpr uint num_processes = 4;
    constexpr uint64 max_lost = num_processes * (4 + 1);
    constexpr uint32 capacity = 64;
    std::minstd_rand random{42};
    for (uint round = 0; round < num_rounds; round++) {
        Pool pool{HeapSharing::Shared, capacity};
        pid_t children[num_processes];
        for (uint i = 0; i < num_processes; i++) {
            children[i] = start_child([&] {
                alarm(60); // do not outlive the test if it fails
                return churn(pool, i + 1, ~(uint64)0);
            });
            ASSERT_GT(children[i], 0);
        }
        // not before the pool is in use
        while (!pool->used_bound()) {
            usleep(10);
        }
        usleep(random() % 2000);
        for (pid_t child : children) {
            kill(child, SIGKILL);
        }
        for (pid_t child : children) {
            int status = 0;
            ASSERT_EQ(waitpid(child, &status, 0), child);
            ASSERT_TRUE(WIFSIGNALED(status)) << "slot has two owners";
        }

        std::vector<uint32> indices = drain(pool);
        EXPECT_GE(indices.size(), capacity - max_lost);
        for (uint32 index : indices) {
            ASSERT_EQ(pool->slot(index), pool.address(index));
            pool->deallocate(pool.address(index));
        }
        ASSERT_EQ(drain(pool), indices);
    }
}
