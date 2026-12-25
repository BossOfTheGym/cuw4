#include "cuw4/core/alloc_shadow.hpp"

#include <atomic>
#include <map>
#include <random>
#include <vector>

#include "common/checks.hpp"
#include "common/threads.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/ptr.hpp"

using namespace cuw4;
using enum AllocState;

namespace {
    // The memory is never accessed, only its addresses matter.
    struct TestShadow {
        explicit TestShadow(uint64 size) : table(size / conf_min_alignment) {
            view = AllocShadowView::create({memory, size}, Memory::from(table.data(), alloc_shadow_size(size)));
        }

        static void* at(uint64 offset) {
            return advance_ptr(memory, (ptrdiff)offset);
        }

        static inline void* const memory = (void*)(uintptr{1} << 32);

        std::vector<AllocRecord> table; // zeroed
        AllocShadowView view;
    };
}

TEST(AllocShadow, TableSize) {
    static_assert(alloc_shadow_size(32) == 8);
    static_assert(alloc_shadow_size(1 << 21) == 1 << 19);
    static_assert(alloc_shadow_size(uint64{1} << conf_max_chunk_size_log2) == uint64{1} << 28);
}

TEST(AllocShadow, Create) {
    alignas(8) char table[32];
    void* memory = TestShadow::memory;
    EXPECT_TRUE(AllocShadowView::create({memory, 128}, {table, 32}));
    EXPECT_TRUE(AllocShadowView::create({memory, 96}, {table, 32}));

    testing::internal::CaptureStderr();
    EXPECT_FALSE(AllocShadowView::create({memory, 128}, {table, 31}));
    EXPECT_FALSE(AllocShadowView::create({memory, 64}, {table + 4, 28}));
    EXPECT_FALSE(AllocShadowView::create({memory, 120}, {table, 32}));
    EXPECT_FALSE(AllocShadowView::create({memory, 128}, {}));
    EXPECT_FALSE(AllocShadowView::create({}, {table, 32}));
    testing::internal::GetCapturedStderr();
}

TEST(AllocShadow, States) {
    TestShadow shadow{256};
    EXPECT_EQ(shadow.table[2], (AllocRecord{0, NeverUsed}));
    shadow.view.record_alloc(shadow.at(64), 50);
    EXPECT_EQ(shadow.table[2], (AllocRecord{50, InUse}));
    shadow.view.record_free(shadow.at(64), 50);
    EXPECT_EQ(shadow.table[2], (AllocRecord{50, Freed}));
    // the same address again, another size
    shadow.view.record_alloc(shadow.at(64), 192);
    EXPECT_EQ(shadow.table[2], (AllocRecord{192, InUse}));

    // nothing else is changed
    for (uint64 i : {0, 1, 3, 4, 5, 6, 7}) {
        EXPECT_EQ(shadow.table[i], (AllocRecord{0, NeverUsed})) << i;
    }
}

TEST(AllocShadow, GreatestChunk) {
    constexpr uint64 max_size = uint64{1} << conf_max_chunk_size_log2;
    TestShadow shadow{max_size};
    shadow.view.record_alloc(shadow.at(0), max_size);
    shadow.view.record_free(shadow.at(0), max_size);
    shadow.view.record_alloc(shadow.at(max_size - 32), 32);
    EXPECT_EQ(shadow.table.back(), (AllocRecord{32, InUse}));
    shadow.view.record_free(shadow.at(max_size - 32), 32);
}

TEST(AllocShadowDeathTest, InvalidFree) {
    TestShadow shadow{1024};
    shadow.view.record_alloc(shadow.at(0), 100);
    shadow.view.record_alloc(shadow.at(128), 32);
    shadow.view.record_free(shadow.at(128), 32);

    EXPECT_DEATH(shadow.view.record_free(shadow.at(32), 32), "invalid free: there is no allocation");
    EXPECT_DEATH(shadow.view.record_free(shadow.at(992), 32), "invalid free: there is no allocation");
    EXPECT_DEATH(shadow.view.record_free(shadow.at(128), 32), "double free");
    EXPECT_DEATH(shadow.view.record_free(shadow.at(128), 31), "double free");
    EXPECT_DEATH(shadow.view.record_free(shadow.at(0), 99), "allocated size is 100(.|\n)*size mismatch");
    // the statements above were executed by children
    shadow.view.record_free(shadow.at(0), 100);
}

TEST(AllocShadowDeathTest, MemoryIsGivenOutTwice) {
    TestShadow shadow{1024};
    shadow.view.record_alloc(shadow.at(64), 100);
    EXPECT_DEATH(shadow.view.record_alloc(shadow.at(64), 32), "allocated size is 100(.|\n)*memory that is in use is given out again");
    shadow.view.record_free(shadow.at(64), 100);
    shadow.view.record_alloc(shadow.at(64), 32);
}

TEST(AllocShadowDeathTest, NotAligned) {
    TestShadow shadow{1024};
    EXPECT_ASSERT(shadow.view.record_alloc(shadow.at(16), 32), "pointer is not aligned");
    EXPECT_ASSERT(shadow.view.record_free(shadow.at(16), 32), "pointer is not aligned");
}

// The memory is divided in different ways, everything is freed before the next one. Every record is compared with the model.
TEST(AllocShadow, OldRecordsAreNeverInUse) {
    constexpr uint64 memory_size = 1 << 14;
    std::minstd_rand random{42};
    TestShadow shadow{memory_size};
    std::vector<AllocRecord> model(memory_size / 32);
    for (uint round = 0; round < 500; round++) {
        std::map<uint64, uint64> allocated; // offset, size
        uint64 max_size = uint64{32} << random() % 8;
        for (uint64 offset = random() % 4 * 32; offset < memory_size;) {
            uint64 size = 1 + random() % std::min(max_size, memory_size - offset);
            shadow.view.record_alloc(shadow.at(offset), size);
            allocated[offset] = size;
            model[offset / 32] = {(uint32)size, InUse};
            offset += align(size, 32);
        }
        ASSERT_EQ(shadow.table, model);
        while (!allocated.empty()) {
            auto found = allocated.lower_bound(random() % memory_size);
            found = found == allocated.end() ? allocated.begin() : found;
            shadow.view.record_free(shadow.at(found->first), found->second);
            model[found->first / 32].state = Freed;
            allocated.erase(found);
        }
        ASSERT_EQ(shadow.table, model);
    }
}

// Every allocation is freed by all threads at once: exactly one of them succeeds.
TEST(AllocShadow, ConcurrentDoubleFree) {
    constexpr uint num_threads = 4;
    constexpr uint64 num_records = 50000;
    TestShadow shadow{num_records * 32};
    for (uint64 i = 0; i < num_records; i++) {
        shadow.view.record_alloc(shadow.at(i * 32), i % 32 + 1);
    }
    std::vector<uint> num_freed[num_threads];
    run_threads(num_threads, [&](uint thread) {
        num_freed[thread].resize(num_records);
        for (uint64 i = 0; i < num_records; i++) {
            AllocRecord previous = shadow.view.exchange_free_(shadow.at(i * 32), i % 32 + 1);
            EXPECT_EQ(previous.size, i % 32 + 1);
            num_freed[thread][i] = previous.state == InUse;
        }
    });
    for (uint64 i = 0; i < num_records; i++) {
        uint total = 0;
        for (const auto& freed : num_freed) {
            total += freed[i];
        }
        ASSERT_EQ(total, 1u) << i;
    }
}

// The owner allocates the same addresses again and again, other threads free them. The only synchronization is the way of a pointer to
// another thread and back, as in an allocator, and it has to be enough.
TEST(AllocShadow, ConcurrentReuse) {
    constexpr uint num_freeing = 3;
    constexpr uint64 num_places = 64;
    constexpr uint64 num_allocations = 300000;
    TestShadow shadow{num_places * 32};
    std::atomic<uint32> sizes[num_places]{}; // zero if the place is free
    std::atomic<bool> done = false;
    run_threads(num_freeing + 1, [&](uint thread) {
        std::minstd_rand random{thread + 1};
        if (thread == num_freeing) {
            for (uint64 i = 0; i < num_allocations; i++) {
                uint64 place = random() % num_places;
                if (!sizes[place].load(std::memory_order_acquire)) {
                    uint32 size = 1 + random() % 32;
                    shadow.view.record_alloc(shadow.at(place * 32), size);
                    sizes[place].store(size, std::memory_order_release);
                }
            }
            done.store(true, std::memory_order_release);
            return;
        }
        // every thread has its own places
        while (!done.load(std::memory_order_acquire)) {
            for (uint64 place = thread; place < num_places; place += num_freeing) {
                if (uint32 size = sizes[place].load(std::memory_order_acquire)) {
                    shadow.view.record_free(shadow.at(place * 32), size);
                    sizes[place].store(0, std::memory_order_release);
                }
            }
        }
    });
}
