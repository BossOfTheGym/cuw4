// Fork in both modes of heap sharing.

#include <atomic>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include "common/api.hpp"
#include "common/fresh_process.hpp"
#include "common/processes.hpp"
#include "cuw4/base/sanitizers.hpp"

using namespace cuw4;

namespace {
    constexpr const char* private_config = "";
    constexpr const char* shared_config = "[allocator]\nheap_sharing = shared\n";

    bool work() {
        std::vector<Block> blocks;
        for (uint32 i = 0; i < 100; i++) {
            blocks.push_back(Block::create(i * 100, i));
        }
        bool valid = true;
        for (Block& block : blocks) {
            valid &= block.destroy();
        }
        return valid;
    }

    // visible to children regardless of the config
    template<class T>
    T* create_shared() {
        void* memory = mmap(nullptr, sizeof(T), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        return new (memory) T{};
    }

    // asan of this process does not know that the memory was allocated by another one
    void expose(const Block& block) {
        unpoison_memory(block.ptr, block.size);
    }
}

TEST(ApiForkPrivate, ChildHasItsOwnHeap) {
    expect_fresh_success(private_config, [] {
        Block inherited = Block::create(1000, 1);
        Block modified = Block::create(1000, 2);
        JOB_CHECK(run_child([&] {
            JOB_CHECK(thread_stats().allocated.count == 0 && allocator_stats().tlas_alive == 0);
            JOB_CHECK(inherited.valid());
            std::memset(modified.ptr, 77, modified.size);
            modified.pattern = 77;

            Block own = Block::create(1000, 3);
            JOB_CHECK(own.ptr && own.ptr != inherited.ptr && own.ptr != modified.ptr);
            // these are ignored, the memory remains readable
            cuw4_free(inherited.ptr, 1000, 16);
            cuw4_free(modified.ptr, 1000, 16);
            JOB_CHECK(allocator_stats().abandoned_frees == 2);
            JOB_CHECK(inherited.valid() && modified.valid() && own.valid());
            JOB_CHECK(thread_stats().allocated.count == 1 && thread_stats().freed.count == 0);
            JOB_CHECK(own.destroy() && work());
            return true;
        }));
        JOB_CHECK(allocator_stats().abandoned_frees == 0);
        JOB_CHECK(inherited.destroy() && modified.destroy() && work());
        return true;
    });
}

// The first operation of the child is a free of memory it does not own.
TEST(ApiForkPrivate, FreeCreatesAllocator) {
    expect_fresh_success(private_config, [] {
        Block block = Block::create(1000, 1);
        return run_child([&] {
            JOB_CHECK(block.destroy() && allocator_stats().abandoned_frees == 1);
            return work();
        });
    });
}

// Every second generation does not use the allocator.
TEST(ApiForkPrivate, Nested) {
    expect_fresh_success(private_config, [] {
        std::vector<Block> blocks;
        auto live = [&](auto&& self, uint32 generation) -> bool {
            if (generation % 2 == 0) {
                blocks.push_back(Block::create(1000, generation));
            }
            if (generation < 7 && !run_child([&] { return self(self, generation + 1); })) {
                return false;
            }
            // one of the blocks belongs to this process if it has used the allocator
            for (Block& block : blocks) {
                JOB_CHECK(block.destroy());
            }
            JOB_CHECK(allocator_stats().abandoned_frees == blocks.size() - (generation % 2 == 0));
            return work();
        };
        return live(live, 0);
    });
}

TEST(ApiForkPrivate, InvalidFreeInChild) {
    static char foreign[16];
    expect_fresh_death(private_config, [] {
        (void)cuw4_alloc(16, 16);
        if (pid_t child = fork()) {
            int status = 0;
            waitpid(child, &status, 0);
            if (WIFSIGNALED(status)) {
                raise(WTERMSIG(status));
            }
            _exit(1);
        }
        cuw4_free(foreign, 16, 1);
        _exit(0);
    }, "does not belong to the allocator");
}

// The config is read once, by the fork if there was nothing before.
TEST(ApiForkPrivate, ChildInheritsOptions) {
    expect_fresh_success("[allocator]\nmax_alignment_log2 = 13\n", [] {
        return run_child([] {
            unsetenv(conf_config_variable);
            JOB_CHECK(cuw4_max_alignment() == 1 << 13 && cuw4_alloc(16, 1 << 13));
            return run_child([] { return cuw4_alloc(16, 1 << 13) && work(); });
        });
    });
}

TEST(ApiForkShared, MemoryIsShared) {
    expect_fresh_success(shared_config, [] {
        auto* from_child = create_shared<Block>();
        Block from_parent = Block::create(1000, 1);
        JOB_CHECK(run_child([&] {
            JOB_CHECK(thread_stats().allocated.count == 0 && allocator_stats().tlas_alive == 1);
            *from_child = Block::create(2000, 2);
            JOB_CHECK(from_child->ptr && allocator_stats().tlas_alive == 2);
            JOB_CHECK(from_parent.destroy() && thread_stats().freed_remotely.count == 1);
            JOB_CHECK(allocator_stats().abandoned_frees == 0);
            return work();
        }));
        cuw4_reclaim();
        JOB_CHECK(thread_stats().reclaimed.bytes == 1024);
        expose(*from_child);
        JOB_CHECK(from_child->destroy() && work());

        // nothing is left of the child, its thread has not retired its tla
        cleanup_all();
        cuw4_reclaim();
        JOB_CHECK(allocator_stats().tlas_alive == 1 && used_chunks(allocator_stats().rca) == 0);
        return true;
    });
}

TEST(ApiForkShared, ForkBeforeFirstOperation) {
    expect_fresh_success(shared_config, [] {
        auto* block = create_shared<Block>();
        JOB_CHECK(run_child([&] {
            // the grandchild has the same heap too
            return run_child([&] {
                *block = Block::create(1000, 5);
                return block->ptr != nullptr;
            });
        }));
        expose(*block);
        return block->destroy() && work();
    });
}

TEST(ApiForkShared, ProcessesWorkTogether) {
    expect_fresh_success(shared_config, [] {
        constexpr uint32 num_children = 4;
        constexpr uint32 num_slots = 64;
        struct Table {
            std::atomic<void*> slots[num_slots];
        };
        auto* table = create_shared<Table>();
        constexpr uint64 size = 500;
        auto job = [&](uint32 seed) {
            for (uint32 i = 0; i < 20000; i++) {
                void* ptr = cuw4_alloc(size, 16);
                JOB_CHECK(ptr);
                *(void**)ptr = ptr;
                ptr = table->slots[(i * 7 + seed) % num_slots].exchange(ptr);
                if (ptr) {
                    unpoison_memory(ptr, size);
                    JOB_CHECK(*(void**)ptr == ptr);
                    cuw4_free(ptr, size, 16);
                }
            }
            return true;
        };
        std::vector<pid_t> children;
        for (uint32 i = 0; i < num_children; i++) {
            children.push_back(start_child([&] { return job(i); }));
        }
        JOB_CHECK(job(num_children));
        for (pid_t child : children) {
            JOB_CHECK(wait_child(child));
        }
        for (std::atomic<void*>& slot : table->slots) {
            cuw4_free(slot.load(), size, 16);
        }
        cleanup_all();
        cuw4_reclaim();
        JOB_CHECK(used_chunks(allocator_stats().rca) == 0);
        return true;
    });
}

namespace {
    struct ApiFork : testing::TestWithParam<const char*> {};
}

INSTANTIATE_TEST_SUITE_P(HeapSharing, ApiFork, testing::Values(private_config, shared_config), [](const auto& info) {
    return info.param == private_config ? "Private" : "Shared";
});

// The forked thread dies in the child. The inherited value of its key must not retire the tla of the parent.
TEST_P(ApiFork, ForkInAnotherThread) {
    expect_fresh_success(GetParam(), [] {
        // ends the child after the thread guard, before sanitizers get confused by the missing threads
        pthread_key_t exit_key;
        JOB_CHECK(pthread_key_create(&exit_key, [](void*) { _exit(0); }) == 0);
        for (bool use_in_child : {false, true}) {
            Block main_block = Block::create(1000, 1);
            bool valid = false;
            std::thread{[&] {
                Block block = Block::create(1000, 2);
                pid_t child = fork();
                if (child == 0) {
                    if (use_in_child && !(main_block.valid() && block.valid() && work())) {
                        _exit(1);
                    }
                    pthread_setspecific(exit_key, &exit_key);
                    pthread_exit(nullptr);
                }
                // both threads of this process keep their tlas
                valid = wait_child(child) && block.destroy() && work() && allocator_stats().tlas_alive == 2;
            }}.join();
            JOB_CHECK(valid && main_block.destroy());
            cleanup_all();
        }
        JOB_CHECK(allocator_stats().tlas_corrupted == 0 && allocator_stats().tlas_alive == 1);
        return work();
    });
}

// Other threads are in the middle of everything, creation of the allocator included.
TEST_P(ApiFork, ForkWhileOthersWork) {
    expect_fresh_success(GetParam(), [] {
        std::atomic<bool> stop = false;
        std::atomic<bool> valid = true;
        std::vector<std::thread> threads;
        for (uint32 i = 0; i < 4; i++) {
            threads.emplace_back([&] {
                while (!stop) {
                    std::thread{[&] {
                        if (!work()) {
                            valid = false;
                        }
                    }}.join();
                }
            });
        }
        bool children_valid = true;
        for (uint32 i = 0; i < 100 && children_valid; i++) {
            children_valid = run_child(work);
        }
        stop = true;
        for (std::thread& thread : threads) {
            thread.join();
        }
        JOB_CHECK(children_valid && valid);
        return work();
    });
}

// Fork handlers of the program can use the allocator, even if this is its first use.
TEST_P(ApiFork, HandlersOfTheProgram) {
    expect_fresh_success(GetParam(), [] {
        static bool valid = true;
        auto handler = [] { valid = valid && work(); };
        JOB_CHECK(pthread_atfork(handler, handler, handler) == 0);
        JOB_CHECK(run_child([] { return valid && work(); }));
        return valid;
    });
}
