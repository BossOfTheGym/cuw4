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
            return view.retire_data(amount);
        }

        RetireReclaimPtr value{};
        RetireReclaimView view{&value};
    };
}

TEST(RetireReclaim, Value) {
    Node node;
    // any content means retired, the flag is needed only if there is none
    for (bool flag : {false, true}) {
        auto ptr = RetireReclaimPtr::from_ptr(&node, flag);
        EXPECT_EQ(ptr.ptr<Node>(), &node);
        EXPECT_TRUE(ptr.retired());
        EXPECT_TRUE(ptr.has_content());

        auto null = RetireReclaimPtr::from_ptr(nullptr, flag);
        EXPECT_EQ(null.ptr(), nullptr);
        EXPECT_EQ(null.retired(), flag);
        EXPECT_FALSE(null.has_content());

        for (uint64 amount : {uint64{1}, uint64{1} << 40, ~uint64{} >> 1}) {
            auto data = RetireReclaimPtr::from_data(amount, flag);
            EXPECT_EQ(data.data(), amount);
            EXPECT_TRUE(data.retired());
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
    auto previous = word.retire(16);
    EXPECT_FALSE(previous.retired());
    EXPECT_FALSE(previous.has_content());
    previous = word.retire(32);
    EXPECT_TRUE(previous.retired());
    EXPECT_EQ(previous.data(), 16u);
    EXPECT_TRUE(word.view.any_retired());

    EXPECT_EQ(word.view.reclaim_reset().data(), 48u);
    EXPECT_FALSE(word.view.any_retired());
    EXPECT_FALSE(word.value.retired());

    // the least amount is enough
    EXPECT_FALSE(word.retire(1).retired());
    previous = word.retire(1);
    EXPECT_TRUE(previous.retired());
    EXPECT_EQ(previous.data(), 1u);
    EXPECT_EQ(word.view.reclaim_reset().data(), 2u);
    EXPECT_FALSE(word.retire(16).retired());
}

// The owner takes the amount and stays responsible for the resource.
TEST(RetireReclaim, DataStaysRetiredAfterReclaim) {
    Word word;
    (void)word.retire(16);
    EXPECT_EQ(word.view.reclaim().data(), 16u);
    EXPECT_FALSE(word.view.any_retired());
    EXPECT_TRUE(word.value.retired());

    auto previous = word.retire(64);
    EXPECT_TRUE(previous.retired());
    EXPECT_EQ(previous.data(), 0u);
    previous = word.retire(32);
    EXPECT_TRUE(previous.retired());
    EXPECT_EQ(previous.data(), 64u);
    EXPECT_EQ(word.view.reclaim_reset().data(), 96u);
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

TEST(RetireReclaimDeathTest, Amount) {
    Word word;
    EXPECT_DEATH((void)word.retire(uint64{0}), "retired amount is zero");
    EXPECT_FALSE(word.retire(~uint64{} >> 1).retired());
    EXPECT_DEATH((void)word.retire(uint64{0}), "retired amount is zero");
    EXPECT_ASSERT((void)word.retire(1), "retired amount does not fit");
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

// Parents live for many rounds, in every round each thread retires its part of every parent. The owner starts the next round of a
// parent when it has all the parts, as if the parent was released and created again. So whoever touches a parent without the right to do it
// meets the next round. The links are not atomic: tsan verifies that the right to use them is passed correctly.
TEST(RetireReclaim, DataIsRetiredByOneThread) {
    constexpr uint num_retiring = 4;
    constexpr uint num_parents = 4;
    constexpr uint64 num_rounds = 20000;
    constexpr uint64 round_amount = num_retiring * (num_retiring + 1) / 2;

    struct alignas(64) Parent {
        Node node{};                    // value: how many times the parent was put into the list
        Word word{};
        std::atomic<bool> in_list{};    // retired by a thread, not reclaimed yet
        alignas(64) std::atomic<uint64> round{};
        uint64 amount{};                // reclaimed in this round
        uint64 num_reclaims{};
    };

    Word root{.value = RetireReclaimPtr::from_ptr(nullptr, true)};
    std::vector<Parent> parents(num_parents);
    std::atomic<bool> failed{false};
    TimeLimit limit;
    run_threads(num_retiring + 1, [&](uint thread) {
        if (thread < num_retiring) {
            for (uint64 round = 0; round < num_rounds; round++) {
                for (Parent& parent : parents) {
                    while (parent.round.load(std::memory_order_acquire) != round) {
                        if (failed.load(std::memory_order_relaxed)) {
                            return;
                        }
                        std::this_thread::yield();
                    }
                    if (parent.word.retire(thread + 1).retired()) {
                        continue;
                    }
                    EXPECT_FALSE(parent.in_list.exchange(true, std::memory_order_relaxed)) << "retired by two threads";
                    parent.node.value++;
                    EXPECT_TRUE(root.retire(&parent.node).retired());
                }
            }
            return;
        }
        for (uint64 left = num_parents * num_rounds; left;) {
            auto* node = root.view.reclaim().ptr<Node>();
            if (!node && !limit.wait()) {
                failed = true;
                FAIL() << "a parent is lost";
            }
            while (node) {
                auto* parent = (Parent*)node;
                node = node->next;
                parent->num_reclaims++;
                EXPECT_TRUE(parent->in_list.exchange(false, std::memory_order_relaxed)) << "reclaimed twice";
                parent->amount += parent->word.view.reclaim_reset().data();
                if (parent->amount < round_amount) {
                    continue;
                }
                EXPECT_EQ(parent->amount, round_amount);
                EXPECT_EQ(parent->word.value.raw, 0u) << "retired after the last part";
                parent->node.next = nullptr;
                parent->amount = 0;
                parent->round.fetch_add(1, std::memory_order_release);
                left--;
            }
        }
    });
    EXPECT_FALSE(root.view.any_retired());
    for (Parent& parent : parents) {
        EXPECT_EQ(parent.round, num_rounds);
        EXPECT_EQ(parent.node.value, parent.num_reclaims);
        EXPECT_FALSE(parent.word.value.retired());
    }
}
