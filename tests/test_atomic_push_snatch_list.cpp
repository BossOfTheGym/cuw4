#include "cuw4/atomic/atomic_push_snatch_list.hpp"

#include <algorithm>
#include <random>
#include <vector>

#include <gtest/gtest.h>

#include "common/threads.hpp"
#include "cuw4/base/backoff.hpp"
#include "cuw4/base/conf.hpp"

using namespace cuw4;

namespace {
    // not atomic: tsan checks that ownership is exclusive and that the previous owner has published the node
    struct alignas(conf_cacheline) Node {
        Node* next{};
        Node* skip{};
        uint64 owner{};
        uint64 num_owners{};
    };

    struct Traits {
        using LinkType = Node*;

        static constexpr LinkType null_link = nullptr;
    };

    struct Ops {
        Node* get_next(Node* node) {
            return node->next;
        }

        void set_next(Node* node, Node* next) {
            node->next = next;
        }

        Node* get_skip(Node* node) {
            return node->skip;
        }

        void set_skip(Node* node, Node* skip) {
            node->skip = skip;
        }
    };

    using ListView = AtomicPushSnatchList<Traits>;
    using Nodes = std::vector<Node*>;

    struct List {
        void push(Node* node) {
            ListView{&head}.push(node, SimpleBackoff{}, Ops{});
        }

        Node* snatch() {
            return ListView{&head}.snatch();
        }

        Node* head{};
    };

    Nodes content(Node* list_head) {
        Nodes nodes;
        for (Node* node = list_head; node; node = node->next) {
            nodes.push_back(node);
        }
        return nodes;
    }

    // skip of every node but the last one points to the node itself or further
    void expect_valid_skips(const Nodes& nodes) {
        for (uint64 i = 0; i + 1 < nodes.size(); i++) {
            ASSERT_NE(std::find(nodes.begin() + i, nodes.end(), nodes[i]->skip), nodes.end()) << i;
        }
    }
}

TEST(AtomicPushSnatchList, Empty) {
    List list;
    EXPECT_EQ(list.snatch(), nullptr);
    list.push(nullptr);
    EXPECT_EQ(list.head, nullptr);
}

TEST(AtomicPushSnatchList, PushNodes) {
    List list;
    Node nodes[4];
    for (Node& node : nodes) {
        node.skip = &nodes[3]; // does not matter for a single node
        list.push(&node);
    }
    Node* snatched = list.snatch();
    EXPECT_EQ(content(snatched), (Nodes{&nodes[3], &nodes[2], &nodes[1], &nodes[0]}));
    EXPECT_EQ(ListView::get_tail(snatched, Ops{}), &nodes[0]);
    EXPECT_EQ(list.snatch(), nullptr);
}

TEST(AtomicPushSnatchList, PushLists) {
    List list, other;
    Node a, b, c, d, e;
    list.push(&b);
    list.push(&a);
    other.push(&e);
    other.push(&d);
    other.push(&c);

    list.push(other.snatch());
    EXPECT_EQ(content(list.head), (Nodes{&c, &d, &e, &a, &b}));
    EXPECT_EQ(c.skip, &e);

    // everything goes back to an empty list
    Node* snatched = list.snatch();
    EXPECT_EQ(list.head, nullptr);
    list.push(snatched);
    EXPECT_EQ(content(list.head), (Nodes{&c, &d, &e, &a, &b}));
    EXPECT_EQ(c.skip, &b);
}

TEST(AtomicPushSnatchList, PushedListIsPassedInTwoSteps) {
    struct CountingOps : Ops {
        Node* get_next(Node* node) {
            num_visited++;
            return Ops::get_next(node);
        }

        uint num_visited{};
    };

    constexpr uint num_lists = 5;
    constexpr uint list_size = 100;
    Node nodes[num_lists][list_size];
    List list;
    for (auto& list_nodes : nodes) {
        List part;
        for (Node& node : list_nodes) {
            part.push(&node);
        }
        list.push(part.snatch());
    }
    CountingOps ops;
    EXPECT_EQ(ListView::get_tail(list.head, ops), &nodes[0][0]);
    EXPECT_EQ(ops.num_visited, num_lists * 2);
}

TEST(AtomicPushSnatchList, PushRetriesWithNewHead) {
    // snatches the content between the read of the head and the CAS
    struct InterferingOps : Ops {
        void set_next(Node* node, Node* next) {
            Ops::set_next(node, next);
            if (!snatched) {
                snatched = list->snatch();
            }
        }

        List* list{};
        Node* snatched{};
    };

    List list;
    Node a, b;
    list.push(&a);
    InterferingOps ops;
    ops.list = &list;
    uint num_backoffs = 0;
    ListView{&list.head}.push(&b, [&] { num_backoffs++; }, ops);
    EXPECT_EQ(num_backoffs, 1u);
    EXPECT_EQ(ops.snatched, &a);
    EXPECT_EQ(content(list.head), (Nodes{&b}));
}

// single nodes are pushed, some nodes are taken from the beginning, the rest is pushed back
TEST(AtomicPushSnatchList, RandomOperations) {
    std::minstd_rand random{42};
    List list;
    Node nodes[32];
    Nodes model, taken;
    for (Node& node : nodes) {
        taken.push_back(&node);
    }
    for (uint i = 0; i < 50000; i++) {
        if (random() % 3 && !taken.empty()) {
            std::swap(taken[random() % taken.size()], taken.back());
            Node* node = taken.back();
            taken.pop_back();
            node->next = nullptr;
            list.push(node);
            model.insert(model.begin(), node);
        } else {
            Node* rest = list.snatch();
            for (uint64 amount = random() % 8; amount > 0 && rest; amount--) {
                taken.push_back(rest);
                model.erase(model.begin());
                rest = rest->next;
            }
            // something may have been pushed while the list was snatched
            if (random() % 2 && !taken.empty()) {
                Node* node = taken.back();
                taken.pop_back();
                node->next = nullptr;
                list.push(node);
                model.push_back(node);
            }
            list.push(rest);
        }
        Nodes nodes_in_list = content(list.head);
        ASSERT_EQ(nodes_in_list, model);
        ASSERT_NO_FATAL_FAILURE(expect_valid_skips(nodes_in_list));
        if (list.head) {
            ASSERT_EQ(ListView::get_tail(list.head, Ops{}), model.back());
        }
    }
}

struct AtomicPushSnatchListStress : testing::TestWithParam<uint> {};

TEST_P(AtomicPushSnatchListStress, NodesAreNotLostOrDuplicated) {
    constexpr uint num_threads = 8;
    constexpr uint num_ops = 1000000;
    const uint num_nodes = GetParam();

    List list;
    std::vector<Node> nodes(num_nodes);
    for (Node& node : nodes) {
        list.push(&node);
    }

    std::vector<uint64> num_taken(num_threads);
    run_threads(num_threads, [&](uint thread) {
        std::minstd_rand random{thread + 1};
        Nodes owned;
        uint64 taken = 0;
        auto push_last = [&] {
            Node* node = owned.back();
            owned.pop_back();
            ASSERT_EQ(node->owner, thread + 1);
            node->owner = 0;
            node->next = nullptr;
            list.push(node);
        };
        for (uint i = 0; i < num_ops && !testing::Test::HasFatalFailure(); i++) {
            if (random() % 2) {
                Node* rest = list.snatch();
                for (uint amount = random() % 4; amount > 0 && rest; amount--) {
                    ASSERT_EQ(rest->owner, 0u);
                    rest->owner = thread + 1;
                    rest->num_owners++;
                    owned.push_back(rest);
                    taken++;
                    rest = rest->next;
                }
                list.push(rest);
            } else if (!owned.empty()) {
                push_last();
            }
        }
        while (!owned.empty()) {
            push_last();
        }
        num_taken[thread] = taken;
    });

    uint64 expected_owners = 0;
    for (uint64 taken : num_taken) {
        expected_owners += taken;
    }
    uint64 total_owners = 0;
    std::vector<bool> visited(num_nodes);
    for (Node* node = list.snatch(); node; node = node->next) {
        uint64 index = node - nodes.data();
        ASSERT_LT(index, num_nodes);
        ASSERT_FALSE(visited[index]) << "node is duplicated";
        visited[index] = true;
        total_owners += node->num_owners;
    }
    EXPECT_EQ(std::ranges::count(visited, true), num_nodes) << "nodes are lost";
    EXPECT_EQ(total_owners, expected_owners);
}

INSTANTIATE_TEST_SUITE_P(NumNodes, AtomicPushSnatchListStress, testing::Values(2, 16, 256));
