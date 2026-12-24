#include "cuw4/atomic/atomic_bump_stack.hpp"

#include <vector>

#include "common/checks.hpp"
#include "common/threads.hpp"

using namespace cuw4;

namespace {
    template<class Link, Link null>
    struct Traits {
        using LinkType = Link;

        static constexpr LinkType null_link = null;
    };

    using StackView = AtomicBumpStackView<Traits<uint32, 0xFFFFFFFF>>;
}

TEST(AtomicBumpStack, GivesOutRange) {
    uint32 top = 10;
    StackView stack{&top, 20};
    for (uint32 i = 10; i < 20; i++) {
        EXPECT_EQ(top, i);
        EXPECT_EQ(stack.bump(), i);
    }
    for (uint i = 0; i < 3; i++) {
        EXPECT_EQ(stack.bump(), stack.null_link);
        EXPECT_EQ(top, 20u);
    }
}

TEST(AtomicBumpStack, EmptyRange) {
    uint32 top = 5;
    StackView stack{&top, 5};
    EXPECT_EQ(stack.bump(), stack.null_link);
    EXPECT_EQ(top, 5u);
}

TEST(AtomicBumpStack, LastIndices) {
    uint32 top = 0xFFFFFFFD;
    StackView stack{&top, 0xFFFFFFFF};
    EXPECT_EQ(stack.bump(), 0xFFFFFFFD);
    EXPECT_EQ(stack.bump(), 0xFFFFFFFE);
    EXPECT_EQ(stack.bump(), stack.null_link);
    EXPECT_EQ(top, 0xFFFFFFFF);
}

TEST(AtomicBumpStackDeathTest, NullLinkIsInRange) {
    uint32 top = 0;
    AtomicBumpStackView<Traits<uint32, 100>> stack{&top, 101};
    EXPECT_ASSERT((void)stack.bump(), "invalid limit");
}

TEST(AtomicBumpStack, EveryIndexIsGivenOutOnce) {
    constexpr uint num_threads = 8;
    constexpr uint32 first = 1000;
    constexpr uint32 limit = 20000;
    for (uint round = 0; round < 20; round++) {
        uint32 top = first;
        std::vector<std::vector<uint32>> links(num_threads);
        run_threads(num_threads, [&](uint thread) {
            StackView stack{&top, limit};
            while (true) {
                uint32 link = stack.bump();
                uint32 bound = std::atomic_ref{top}.load(std::memory_order_relaxed);
                ASSERT_LE(bound, limit);
                if (link == stack.null_link) {
                    ASSERT_EQ(bound, limit);
                    break;
                }
                ASSERT_LT(link, bound);
                ASSERT_TRUE(links[thread].empty() || links[thread].back() < link);
                links[thread].push_back(link);
            }
        });

        std::vector<uint> count(limit);
        for (auto& thread_links : links) {
            for (uint32 link : thread_links) {
                count[link]++;
            }
        }
        for (uint32 link = 0; link < limit; link++) {
            ASSERT_EQ(count[link], link >= first) << link;
        }
        EXPECT_EQ(top, limit);
    }
}
