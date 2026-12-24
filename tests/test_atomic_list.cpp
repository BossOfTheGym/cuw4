#include "cuw4/atomic/atomic_list.hpp"

#include <random>
#include <vector>

#include "common/checks.hpp"
#include "common/threads.hpp"
#include "cuw4/base/backoff.hpp"

using namespace cuw4;

namespace {
    struct Traits {
        using LinkType = uint32;

        static constexpr LinkType null_link = 0xFFFFFFFF;
    };

    using ListHead = AtomicListHead<Traits>;
    using ListView = AtomicListView<Traits>;

    constexpr uint32 null_link = Traits::null_link;

    struct Ops {
        void set_next(uint32 node, uint32 next) {
            std::atomic_ref{links[node]}.store(next, std::memory_order_relaxed);
        }

        uint32 get_next(uint32 node) {
            return std::atomic_ref{links[node]}.load(std::memory_order_relaxed);
        }

        uint32* links{};
    };

    struct List {
        explicit List(uint32 num_nodes) : links(num_nodes) {}

        void push(uint32 node) {
            ListView{&head}.push(node, SimpleBackoff{}, Ops{links.data()});
        }

        uint32 pop() {
            return ListView{&head}.pop(SimpleBackoff{}, Ops{links.data()});
        }

        ListHead head;
        std::vector<uint32> links;
    };

    // runs the interference once, between the read of the head and the CAS of the tested operation
    template<class Interference>
    struct InterferingOps : Ops {
        InterferingOps(Ops ops, Interference interference) : Ops{ops}, interference{interference} {}

        void set_next(uint32 node, uint32 next) {
            Ops::set_next(node, next);
            interfere();
        }

        uint32 get_next(uint32 node) {
            uint32 next = Ops::get_next(node);
            interfere();
            return next;
        }

        void interfere() {
            if (!interfered) {
                interfered = true;
                interference();
            }
        }

        Interference interference;
        bool interfered{};
    };
}

TEST(AtomicList, EmptyByDefault) {
    List list{1};
    EXPECT_EQ(list.pop(), null_link);
    EXPECT_EQ(list.head.next, null_link);
    EXPECT_EQ(list.head.version, 0u);
}

TEST(AtomicList, RandomOperations) {
    constexpr uint32 num_nodes = 64;
    std::minstd_rand random{42};
    List list{num_nodes};
    std::vector<uint32> pushed;
    std::vector<uint32> popped;
    for (uint32 node = 0; node < num_nodes; node++) {
        popped.push_back(node);
    }
    for (uint i = 0; i < 100000; i++) {
        uint32 version = list.head.version;
        if (random() % 2 && !popped.empty()) {
            std::swap(popped[random() % popped.size()], popped.back());
            list.push(popped.back());
            pushed.push_back(popped.back());
            popped.pop_back();
        } else if (!pushed.empty()) {
            ASSERT_EQ(list.pop(), pushed.back());
            popped.push_back(pushed.back());
            pushed.pop_back();
        } else {
            ASSERT_EQ(list.pop(), null_link);
            version--;
        }
        ASSERT_EQ(list.head.version, version + 1);
    }
}

TEST(AtomicList, VersionOverflow) {
    List list{2};
    list.head.version = 0xFFFFFFFE;
    list.push(0);
    list.push(1);
    EXPECT_EQ(list.head.version, 0u);
    EXPECT_EQ(list.head.next, 1u);
    EXPECT_EQ(list.pop(), 1u);
    EXPECT_EQ(list.pop(), 0u);
    EXPECT_EQ(list.pop(), null_link);
}

// the head is the same node again, but its next has changed
TEST(AtomicList, PopDetectsAba) {
    List list{3};
    list.push(2);
    list.push(1);
    list.push(0);
    InterferingOps ops{Ops{list.links.data()}, [&] {
        EXPECT_EQ(list.pop(), 0u);
        EXPECT_EQ(list.pop(), 1u);
        list.push(0);
    }};
    EXPECT_EQ(ListView{&list.head}.pop(SimpleBackoff{}, ops), 0u);
    EXPECT_EQ(list.pop(), 2u);
    EXPECT_EQ(list.pop(), null_link);
}

TEST(AtomicList, PopRetriesUntilEmpty) {
    List list{1};
    list.push(0);
    uint num_backoffs = 0;
    InterferingOps ops{Ops{list.links.data()}, [&] { EXPECT_EQ(list.pop(), 0u); }};
    EXPECT_EQ(ListView{&list.head}.pop([&] { num_backoffs++; }, ops), null_link);
    EXPECT_EQ(num_backoffs, 1u);
}

TEST(AtomicList, PushRetriesWithNewHead) {
    List list{3};
    list.push(0);
    uint num_backoffs = 0;
    InterferingOps ops{Ops{list.links.data()}, [&] {
        EXPECT_EQ(list.pop(), 0u);
        list.push(1);
    }};
    ListView{&list.head}.push(2, [&] { num_backoffs++; }, ops);
    EXPECT_EQ(num_backoffs, 1u);
    EXPECT_EQ(list.pop(), 2u);
    EXPECT_EQ(list.pop(), 1u);
    EXPECT_EQ(list.pop(), null_link);
}

TEST(AtomicListDeathTest, NullNode) {
    List list{1};
    EXPECT_ASSERT(list.push(null_link), "invalid node");
}

struct AtomicListStress : testing::TestWithParam<uint32> {};

// The fewer nodes there are the more often the same node is reused. Payload is not atomic: tsan checks that ownership is
// exclusive and that the previous owner has published the payload.
TEST_P(AtomicListStress, NodesAreNotLostOrDuplicated) {
    struct alignas(conf_cacheline) Node {
        uint64 owner{};
        uint64 num_owners{};
    };

    constexpr uint num_threads = 8;
    constexpr uint num_ops = 500000;
    const uint32 num_nodes = GetParam();

    List list{num_nodes};
    std::vector<Node> nodes(num_nodes);
    for (uint32 node = 0; node < num_nodes; node++) {
        list.push(node);
    }

    std::vector<uint64> num_pops(num_threads);
    run_threads(num_threads, [&](uint thread) {
        std::minstd_rand random{thread + 1};
        std::vector<uint32> owned;
        uint64 pops = 0;
        auto push_last = [&] {
            uint32 node = owned.back();
            owned.pop_back();
            ASSERT_EQ(nodes[node].owner, thread + 1);
            nodes[node].owner = 0;
            list.push(node);
        };
        for (uint i = 0; i < num_ops && !testing::Test::HasFatalFailure(); i++) {
            if (random() % 2) {
                uint32 node = list.pop();
                if (node != null_link) {
                    ASSERT_EQ(nodes[node].owner, 0u);
                    nodes[node].owner = thread + 1;
                    nodes[node].num_owners++;
                    owned.push_back(node);
                    pops++;
                }
            } else if (!owned.empty()) {
                push_last();
            }
        }
        while (!owned.empty()) {
            push_last();
        }
        num_pops[thread] = pops;
    });

    uint64 expected_owners = 0;
    for (uint64 pops : num_pops) {
        expected_owners += pops;
    }
    uint64 total_owners = 0;
    std::vector<bool> visited(num_nodes);
    for (uint32 i = 0; i < num_nodes; i++) {
        uint32 node = list.pop();
        ASSERT_LT(node, num_nodes) << "node is lost";
        ASSERT_FALSE(visited[node]) << "node is duplicated";
        visited[node] = true;
        total_owners += nodes[node].num_owners;
    }
    EXPECT_EQ(list.pop(), null_link);
    EXPECT_EQ(total_owners, expected_owners);
}

INSTANTIATE_TEST_SUITE_P(NumNodes, AtomicListStress, testing::Values(2, 8, 1024));
