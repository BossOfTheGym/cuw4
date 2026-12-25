#include "cuw4/sys/robust_lock.hpp"

#include <atomic>
#include <csignal>
#include <new>
#include <thread>
#include <type_traits>

#include <gtest/gtest.h>
#include <unistd.h>

#include "common/heap_sharing.hpp"
#include "common/processes.hpp"
#include "common/threads.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/sys/vmem.hpp"

using namespace cuw4;

static_assert(std::is_trivially_copyable_v<RobustLock> && std::is_trivially_default_constructible_v<RobustLock>);

namespace {
    // Lock with the data it protects, in memory with the given sharing.
    struct State {
        RobustLock lock;
        uint64 value;
        int ready; // atomic
    };

    class RobustLockTest : public testing::TestWithParam<HeapSharing> {
    protected:
        void SetUp() override {
            range = vmem_reserve(sizeof(State), alignof(State), GetParam());
            ASSERT_TRUE(range);
            ASSERT_TRUE(vmem_commit(range.ptr, range.size, GetParam()));
            state = new (range.ptr) State{};
            lock = RobustLockView::create(Memory::from(&state->lock), GetParam());
            ASSERT_TRUE(lock);
        }

        void TearDown() override {
            vmem_release(range);
        }

        RobustLockStatus try_lock_in_thread() {
            RobustLockStatus status{};
            std::jthread{[&] {
                status = lock.try_lock();
                if (status != RobustLockStatus::Busy) {
                    lock.unlock();
                }
            }}.join();
            return status;
        }

        VMemRange range;
        State* state{};
        RobustLockView lock;
    };

    using RobustLockDeathTest = RobustLockTest;
    using SharedRobustLockTest = RobustLockTest;

    void set_ready(State* state) {
        std::atomic_ref{state->ready}.store(1, std::memory_order_release);
    }

    void wait_ready(State* state) {
        while (!std::atomic_ref{state->ready}.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }
}

INSTANTIATE_TEST_SUITE_P(HeapSharing, RobustLockTest, testing::Values(HeapSharing::Private, HeapSharing::Shared));
INSTANTIATE_TEST_SUITE_P(HeapSharing, RobustLockDeathTest, testing::Values(HeapSharing::Private, HeapSharing::Shared));
INSTANTIATE_TEST_SUITE_P(HeapSharing, SharedRobustLockTest, testing::Values(HeapSharing::Shared));

TEST_P(RobustLockTest, LockAndUnlock) {
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Acquired);
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Busy);
    EXPECT_EQ(try_lock_in_thread(), RobustLockStatus::Busy);
    lock.unlock();
    EXPECT_EQ(try_lock_in_thread(), RobustLockStatus::Acquired);
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Acquired);
    lock.unlock();
}

TEST_P(RobustLockTest, ThreadDeath) {
    for (uint64 i = 1; i <= 3; i++) {
        std::jthread{[&] {
            // the previous owner is dead since the second iteration
            EXPECT_EQ(lock.try_lock(), i == 1 ? RobustLockStatus::Acquired : RobustLockStatus::OwnerDead);
            state->value = i;
            tsan_release(lock.lock);
        }}.join();
    }

    EXPECT_EQ(lock.try_lock(), RobustLockStatus::OwnerDead);
    EXPECT_EQ(state->value, 3u);
    EXPECT_EQ(try_lock_in_thread(), RobustLockStatus::Busy);
    lock.unlock();
    // death is reported once
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Acquired);
    lock.unlock();
}

TEST_P(RobustLockTest, Holder) {
    EXPECT_EQ(lock.holder(), 0u);
    std::jthread{[&] {
        EXPECT_EQ(lock.try_lock(), RobustLockStatus::Acquired);
        EXPECT_EQ(lock.holder(), (uint32)gettid());
        tsan_release(lock.lock);
    }}.join();
    // the owner is dead
    EXPECT_EQ(lock.holder(), 0u);
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::OwnerDead);
    EXPECT_EQ(lock.holder(), (uint32)gettid());
    lock.unlock();
    EXPECT_EQ(lock.holder(), 0u);
}

// Every thread increments the counter and either releases the lock or dies with it.
TEST_P(RobustLockTest, ThreadDeathStress) {
    constexpr uint num_threads = 8;
    constexpr uint num_rounds = 200;
    std::atomic<uint64> num_deaths = 0;
    std::atomic<uint64> num_reported = 0;
    for (uint round = 0; round < num_rounds; round++) {
        run_threads(num_threads, [&](uint thread) {
            RobustLockStatus status;
            while ((status = lock.try_lock()) == RobustLockStatus::Busy) {
                std::this_thread::yield();
            }
            num_reported += status == RobustLockStatus::OwnerDead;
            state->value++;
            if ((thread + round) % 2) {
                lock.unlock();
            } else {
                num_deaths++;
                tsan_release(lock.lock);
            }
        });
    }
    num_reported += lock.try_lock() == RobustLockStatus::OwnerDead;
    EXPECT_EQ(state->value, num_threads * num_rounds);
    EXPECT_EQ(num_deaths, num_threads * num_rounds / 2);
    EXPECT_EQ(num_reported, num_deaths);
    lock.unlock();
}

TEST_P(RobustLockTest, CreateInInvalidMemory) {
    alignas(RobustLock) char buffer[sizeof(RobustLock) * 2];
    testing::internal::CaptureStderr();
    EXPECT_FALSE(RobustLockView::create({}, GetParam()));
    EXPECT_FALSE(RobustLockView::create(Memory::from(buffer, sizeof(RobustLock) - 1), GetParam()));
    EXPECT_FALSE(RobustLockView::create(Memory::from(buffer + 1, sizeof(RobustLock)), GetParam()));
    testing::internal::GetCapturedStderr();
}

TEST_P(RobustLockDeathTest, UnlockByNotOwner) {
    EXPECT_DEATH(lock.unlock(), "does not own it");
    std::jthread{[&] { EXPECT_EQ(lock.try_lock(), RobustLockStatus::Acquired); }}.join();
    EXPECT_DEATH(lock.unlock(), "does not own it");
}

// the child does not become an owner of locks held by the parent
TEST_P(RobustLockTest, ForkedChildDoesNotOwnLock) {
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Acquired);
    EXPECT_TRUE(run_child([&] { return lock.try_lock() == RobustLockStatus::Busy; }));
    // and its death does not release them
    EXPECT_EQ(try_lock_in_thread(), RobustLockStatus::Busy);
    lock.unlock();
}

TEST_P(SharedRobustLockTest, LockIsVisibleToOtherProcess) {
    pid_t child = start_child([&] {
        if (lock.try_lock() != RobustLockStatus::Acquired) {
            return false;
        }
        set_ready(state);
        while (std::atomic_ref{state->ready}.load(std::memory_order_acquire) == 1) {
            std::this_thread::yield();
        }
        lock.unlock();
        return true;
    });
    wait_ready(state);
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Busy);
    std::atomic_ref{state->ready}.store(2, std::memory_order_release);
    EXPECT_TRUE(wait_child(child));
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Acquired);
    lock.unlock();
}

// the lock is held during fork, then it is passed to the child and back
TEST_P(SharedRobustLockTest, ForkWithHeldLock) {
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Acquired);
    pid_t child = start_child([&] {
        set_ready(state);
        RobustLockStatus status;
        std::jthread{[&] {
            while ((status = lock.try_lock()) == RobustLockStatus::Busy) {
                std::this_thread::yield();
            }
            lock.unlock();
        }}.join();
        return status == RobustLockStatus::Acquired;
    });
    wait_ready(state);
    lock.unlock();
    EXPECT_TRUE(wait_child(child));
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Acquired);
    lock.unlock();
}

TEST_P(SharedRobustLockTest, ProcessExit) {
    EXPECT_TRUE(run_child([&] {
        state->value = 1;
        return lock.try_lock() == RobustLockStatus::Acquired;
    }));
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::OwnerDead);
    EXPECT_EQ(state->value, 1u);
    lock.unlock();
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Acquired);
    lock.unlock();
}

TEST_P(SharedRobustLockTest, KilledProcess) {
    pid_t child = start_child([&] {
        if (lock.try_lock() != RobustLockStatus::Acquired) {
            return false;
        }
        set_ready(state);
        while (true) {
            pause();
        }
    });
    ASSERT_GT(child, 0);
    wait_ready(state);
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Busy);
    ASSERT_EQ(kill(child, SIGKILL), 0);
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    EXPECT_TRUE(WIFSIGNALED(status));
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::OwnerDead);
    lock.unlock();
}

// The parent dies, its child outlives it: a grandchild of the test takes the lock over.
TEST_P(SharedRobustLockTest, ChildTakesLockOfDeadParent) {
    EXPECT_TRUE(run_child([&] {
        if (lock.try_lock() != RobustLockStatus::Acquired) {
            return false;
        }
        return start_child([&] {
            RobustLockStatus status;
            while ((status = lock.try_lock()) == RobustLockStatus::Busy) {
                std::this_thread::yield();
            }
            state->value = status == RobustLockStatus::OwnerDead;
            lock.unlock();
            set_ready(state);
            return true;
        }) > 0;
    }));
    wait_ready(state);
    EXPECT_EQ(state->value, 1u);
    EXPECT_EQ(lock.try_lock(), RobustLockStatus::Acquired);
    lock.unlock();
}

// Every process increments the counter, some of them die with the lock.
TEST_P(SharedRobustLockTest, ProcessDeathStress) {
    constexpr uint num_processes = 8;
    constexpr uint num_rounds = 50;
    constexpr uint num_increments = 100;
    for (uint round = 0; round < num_rounds; round++) {
        pid_t children[num_processes];
        for (uint i = 0; i < num_processes; i++) {
            children[i] = start_child([&] {
                for (uint increment = 0; increment < num_increments; increment++) {
                    while (lock.try_lock() == RobustLockStatus::Busy) {
                        std::this_thread::yield();
                    }
                    state->value++;
                    if (i % 2 && increment + 1 == num_increments) {
                        kill(getpid(), SIGKILL);
                    }
                    lock.unlock();
                }
                return true;
            });
        }
        for (uint i = 0; i < num_processes; i++) {
            int status = 0;
            ASSERT_EQ(waitpid(children[i], &status, 0), children[i]);
            EXPECT_EQ(WIFSIGNALED(status), i % 2 == 1);
        }
    }
    EXPECT_EQ(state->value, num_processes * num_rounds * num_increments);
}
