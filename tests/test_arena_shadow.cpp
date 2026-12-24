#include "cuw4/core/arena_shadow.hpp"

#include <atomic>
#include <map>
#include <random>
#include <vector>

#include "common/checks.hpp"
#include "common/threads.hpp"

using namespace cuw4;
using enum ArenaShadowStatus;

namespace {
    struct TestShadow {
        explicit TestShadow(uint64 num_records) : words(2 + num_records, ~uint64{}) {
            view = ArenaShadowView::create(Memory::from(words.data(), words.size() * sizeof(uint64)));
        }

        std::vector<uint64> words; // filled with garbage
        ArenaShadowView view;
    };
}

TEST(ArenaShadow, Create) {
    alignas(8) char memory[64];
    EXPECT_TRUE(ArenaShadowView::create({memory, 24}));
    EXPECT_EQ(ArenaShadowView::create({memory, 24}).shadow->capacity, 1u);
    EXPECT_EQ(ArenaShadowView::create({memory, 31}).shadow->capacity, 1u);
    EXPECT_EQ(ArenaShadowView::create({memory, 64}).shadow->capacity, 6u);

    EXPECT_FALSE(ArenaShadowView::create({memory, 23}));
    EXPECT_FALSE(ArenaShadowView::create({memory + 4, 32}));
    EXPECT_FALSE(ArenaShadowView::create({}));
}

TEST(ArenaShadow, Statuses) {
    TestShadow shadow{8};
    EXPECT_EQ(shadow.view.record_free(0, 16), InvalidFree);

    shadow.view.record_alloc(0, 100);
    shadow.view.record_alloc(128, 1);
    shadow.view.record_alloc(144, 64);
    EXPECT_EQ(shadow.view.record_free(16, 100), InvalidFree);
    EXPECT_EQ(shadow.view.record_free(160, 64), InvalidFree);
    EXPECT_EQ(shadow.view.record_free(128, 16), SizeMismatch);
    // a mismatch does not free the memory
    EXPECT_EQ(shadow.view.record_free(128, 1), Ok);
    EXPECT_EQ(shadow.view.record_free(128, 1), DoubleFree);
    EXPECT_EQ(shadow.view.record_free(128, 16), DoubleFree);
    EXPECT_EQ(shadow.view.record_free(0, 100), Ok);
    EXPECT_EQ(shadow.view.record_free(144, 64), Ok);
}

TEST(ArenaShadow, BiggestValues) {
    constexpr uint64 max_size = uint64{1} << conf_max_chunk_size_log2;
    TestShadow shadow{2};
    shadow.view.record_alloc(0, max_size);
    shadow.view.record_alloc(max_size - 16, 16);
    EXPECT_EQ(shadow.view.record_free(max_size - 16, 16), Ok);
    EXPECT_EQ(shadow.view.record_free(0, max_size), Ok);
}

TEST(ArenaShadow, FullAndReset) {
    TestShadow shadow{3};
    for (uint64 round = 0; round < 3; round++) {
        for (uint64 i = 0; i < 3; i++) {
            EXPECT_FALSE(shadow.view.full());
            shadow.view.record_alloc(i * 16, round + 1);
        }
        EXPECT_TRUE(shadow.view.full());
        EXPECT_EQ(shadow.view.record_free(32, round + 1), Ok);
        shadow.view.reset();
        EXPECT_FALSE(shadow.view.full());
        EXPECT_EQ(shadow.view.record_free(0, round + 1), InvalidFree);
    }
}

TEST(ArenaShadow, RandomOperations) {
    struct Allocation {
        uint64 size;
        bool in_use;
    };

    constexpr uint64 num_records = 1000;
    std::minstd_rand random{42};
    TestShadow shadow{num_records};
    std::map<uint64, Allocation> model;
    uint64 top = 0;
    while (!shadow.view.full()) {
        top += random() % 4 * 16;
        uint64 size = 1 + random() % 64;
        shadow.view.record_alloc(top, size);
        model[top] = {size, true};
        top += 64;

        for (uint i = 0; i < 4; i++) {
            uint64 rel_addr = random() % (top / 16 + 2) * 16;
            auto found = model.find(rel_addr);
            if (found == model.end()) {
                ASSERT_EQ(shadow.view.record_free(rel_addr, 16), InvalidFree);
                continue;
            }
            Allocation& allocation = found->second;
            bool wrong_size = random() % 2;
            auto expected = !allocation.in_use ? DoubleFree : wrong_size ? SizeMismatch : Ok;
            ASSERT_EQ(shadow.view.record_free(rel_addr, allocation.size + wrong_size), expected);
            allocation.in_use &= expected != Ok;
        }
    }
    EXPECT_EQ(model.size(), num_records);
}

TEST(ArenaShadowDeathTest, Misuse) {
    TestShadow shadow{2};
    shadow.view.record_alloc(16, 16);
    EXPECT_ASSERT(shadow.view.record_alloc(16, 16), "not in ascending order");
    EXPECT_ASSERT(shadow.view.record_alloc(uint64{1} << 31, 16), "does not fit into a record");
    EXPECT_ASSERT(shadow.view.record_alloc(32, uint64{1} << 31), "does not fit into a record");
    shadow.view.record_alloc(32, 16);
    EXPECT_DEATH(shadow.view.record_alloc(48, 16), "no place for a record");
}

// Every allocation is freed by all threads at once while the owner adds new records.
TEST(ArenaShadow, ConcurrentDoubleFree) {
    constexpr uint num_freeing = 3;
    constexpr uint64 num_records = 50000;
    TestShadow shadow{num_records};
    std::atomic<uint64> num_published{0};
    std::atomic<uint64> num_freed{0};
    run_threads(num_freeing + 1, [&](uint thread) {
        if (thread == num_freeing) {
            for (uint64 i = 0; i < num_records; i++) {
                shadow.view.record_alloc(i * 16, 16);
                // tells only that there is something to free, the shadow itself must make the record visible
                num_published.store(i + 1, std::memory_order_relaxed);
            }
            return;
        }
        for (uint64 i = 0; i < num_records; i++) {
            while (num_published.load(std::memory_order_relaxed) <= i) {
                std::this_thread::yield();
            }
            auto status = shadow.view.record_free(i * 16, 16);
            // the counter may be seen before the record: the pointer is passed without synchronization
            while (status == InvalidFree) {
                status = shadow.view.record_free(i * 16, 16);
            }
            EXPECT_TRUE(status == Ok || status == DoubleFree);
            num_freed.fetch_add(status == Ok, std::memory_order_relaxed);
        }
    });
    EXPECT_EQ(num_freed.load(), num_records);
}
