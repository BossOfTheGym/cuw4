#include "cuw4/core/retire_reclaim.hpp"

#include <atomic>
#include <vector>

#include "common/checks.hpp"
#include "common/threads.hpp"
#include "cuw4/base/backoff.hpp"

using namespace cuw4;

namespace {
    struct Node {
        Node* next{};
        uint64 value{};
    };

    struct NodeOps {
        void set_next(void* node, void* next) const {
            ((Node*)node)->next = (Node*)next;
        }
    };

    struct Word {
        RetireReclaimPtr retire(Node* node) {
            return view.retire_ptr(node, SimpleBackoff{}, NodeOps{});
        }

        RetireReclaimPtr retire(uint64 amount) {
            return view.retire_data(amount, SimpleBackoff{});
        }

        RetireReclaimPtr value{};
        RetireReclaimView view{&value};
    };
}

TEST(RetireReclaim, Value) {
    Node node;
    for (bool retired : {false, true}) {
        auto ptr = RetireReclaimPtr::from_ptr(&node, retired);
        EXPECT_EQ(ptr.ptr<Node>(), &node);
        EXPECT_EQ(ptr.retired(), retired);
        EXPECT_TRUE(ptr.has_content());

        auto null = RetireReclaimPtr::from_ptr(nullptr, retired);
        EXPECT_EQ(null.ptr(), nullptr);
        EXPECT_EQ(null.retired(), retired);
        EXPECT_FALSE(null.has_content());

        for (uint64 amount : {uint64{1}, uint64{1} << 40, ~uint64{} >> 1}) {
            auto data = RetireReclaimPtr::from_data(amount, retired);
            EXPECT_EQ(data.data(), amount);
            EXPECT_EQ(data.retired(), retired);
            EXPECT_TRUE(data.has_content());
        }
    }
    EXPECT_FALSE(RetireReclaimPtr{}.retired());
    EXPECT_FALSE(RetireReclaimPtr{}.has_content());
}

TEST(RetireReclaim, List) {
    Word word;
    Node a, b, c;
    EXPECT_FALSE(word.view.any_retired());

    auto previous = word.retire(&a);
    EXPECT_FALSE(previous.retired());
    EXPECT_FALSE(previous.has_content());
    previous = word.retire(&b);
    EXPECT_TRUE(previous.retired());
    EXPECT_EQ(previous.ptr<Node>(), &a);
    EXPECT_TRUE(word.view.any_retired());

    auto reclaimed = word.view.reclaim();
    EXPECT_EQ(reclaimed.ptr<Node>(), &b);
    EXPECT_EQ(b.next, &a);
    EXPECT_EQ(a.next, nullptr);
    EXPECT_FALSE(word.view.any_retired());

    // the flag is still raised
    previous = word.retire(&c);
    EXPECT_TRUE(previous.retired());
    EXPECT_EQ(previous.ptr(), nullptr);
    EXPECT_EQ(word.view.reclaim_reset().ptr<Node>(), &c);

    // and now it is not
    EXPECT_FALSE(word.retire(&a).retired());
}

TEST(RetireReclaim, Data) {
    Word word;
    EXPECT_FALSE(word.retire(16).retired());
    auto previous = word.retire(32);
    EXPECT_TRUE(previous.retired());
    EXPECT_EQ(previous.data(), 16u);
    EXPECT_TRUE(word.view.any_retired());

    EXPECT_EQ(word.view.reclaim().data(), 48u);
    EXPECT_FALSE(word.view.any_retired());
    EXPECT_TRUE(word.retire(64).retired());
    EXPECT_EQ(word.view.reclaim_reset().data(), 64u);
    EXPECT_FALSE(word.value.retired());
}

TEST(RetireReclaim, TryReset) {
    Word word;
    (void)word.retire(16);
    EXPECT_FALSE(word.view.try_reset());
    EXPECT_EQ(word.value.data(), 16u);
    EXPECT_TRUE(word.value.retired());

    (void)word.view.reclaim();
    EXPECT_TRUE(word.view.try_reset());
    EXPECT_FALSE(word.value.retired());
}

TEST(RetireReclaimDeathTest, Misuse) {
    Word word;
    EXPECT_DEATH((void)word.view.reclaim(), "resource that is not retired");
    EXPECT_DEATH((void)word.view.reclaim_reset(), "resource that is not retired");
    EXPECT_DEATH((void)word.view.try_reset(), "resource that is not retired");
    EXPECT_ASSERT((void)RetireReclaimPtr::from_ptr((char*)&word + 1, false), "pointer is not aligned");
    EXPECT_ASSERT((void)RetireReclaimPtr::from_data(uint64{1} << 63, false), "amount does not fit");
}

// The flag of the root is always raised. Every node goes through the root many times, the owner gives it back each time.
TEST(RetireReclaim, OwnerGetsEveryNodeOnce) {
    constexpr uint num_retiring = 4;
    constexpr uint nodes_per_thread = 64;
    constexpr uint64 rounds = 5000;

    struct alignas(64) SharedNode {
        Node node{};
        std::atomic<bool> retired{};
    };

    Word root{.value = RetireReclaimPtr::from_ptr(nullptr, true)};
    std::vector<SharedNode> nodes(num_retiring * nodes_per_thread);
    TimeLimit limit;
    run_threads(num_retiring + 1, [&](uint thread) {
        if (thread == num_retiring) {
            uint64 left = nodes.size() * rounds;
            while (left) {
                auto* node = root.view.reclaim().ptr<Node>();
                if (!node && !limit.wait()) {
                    return;
                }
                while (node) {
                    Node* next = node->next;
                    auto* shared = (SharedNode*)node;
                    EXPECT_TRUE(shared->retired.load(std::memory_order_relaxed));
                    node->value++;
                    shared->retired.store(false, std::memory_order_release);
                    node = next;
                    left--;
                }
            }
            return;
        }
        for (uint64 round = 0; round < rounds; round++) {
            for (uint i = 0; i < nodes_per_thread; i++) {
                SharedNode& shared = nodes[thread * nodes_per_thread + i];
                while (shared.retired.load(std::memory_order_acquire)) {
                    ASSERT_TRUE(limit.wait()) << "node is lost";
                }
                EXPECT_EQ(shared.node.value, 2 * round);
                shared.node.value++;
                shared.retired.store(true, std::memory_order_relaxed);
                EXPECT_TRUE(root.retire(&shared.node).retired());
            }
        }
    });
    EXPECT_FALSE(root.view.any_retired());
    for (SharedNode& shared : nodes) {
        EXPECT_EQ(shared.node.value, 2 * rounds);
    }
}

// Nobody owns the word: the thread that raises the flag reclaims until it can be reset. tsan verifies that threads that
// replace each other are synchronized.
TEST(RetireReclaim, FlagIsALock) {
    constexpr uint num_threads = 4;
    constexpr uint64 nodes_per_thread = 100000;

    Word word;
    std::vector<Node> nodes(num_threads * nodes_per_thread);
    uint64 num_raised = 0;
    uint64 num_reclaimed = 0;
    run_threads(num_threads, [&](uint thread) {
        for (uint64 i = 0; i < nodes_per_thread; i++) {
            if (word.retire(&nodes[thread * nodes_per_thread + i]).retired()) {
                continue;
            }
            num_raised++; // before reclaim: retire itself must synchronize with the reset
            do {
                for (auto* node = word.view.reclaim().ptr<Node>(); node; node = node->next) {
                    node->value++;
                    num_reclaimed++;
                }
            } while (!word.view.try_reset());
        }
    });
    EXPECT_FALSE(word.value.retired());
    EXPECT_EQ(num_reclaimed, nodes.size());
    EXPECT_GE(num_raised, 1u);
    for (Node& node : nodes) {
        ASSERT_EQ(node.value, 1u);
    }
}

TEST(RetireReclaim, DataIsNotLost) {
    constexpr uint num_threads = 4;
    constexpr uint64 retires_per_thread = 200000;

    Word word;
    uint64 total = 0;
    run_threads(num_threads, [&](uint thread) {
        for (uint64 i = 0; i < retires_per_thread; i++) {
            if (word.retire(thread + 1).retired()) {
                continue;
            }
            do {
                total += word.view.reclaim().data();
            } while (!word.view.try_reset());
        }
    });
    EXPECT_EQ(total, retires_per_thread * num_threads * (num_threads + 1) / 2);
}
