#include "cuw4/core/graveyard.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <new>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "common/checks.hpp"
#include "common/processes.hpp"
#include "common/threads.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/sys/vmem.hpp"

using namespace cuw4;

namespace {
    // Not atomic in tests with threads: tsan checks that ownership is exclusive and that the previous owner has published the
    // element.
    struct alignas(conf_cacheline) Element {
        static Element* from(GraveyardEntry* entry) {
            return cuw4_field_to_obj(entry, Element, entry);
        }

        uint64 owner{};
        uint64 num_owners{};
        GraveyardEntry entry{};
    };

    constexpr uint32 num_slots = conf_graveyard_slots;
    constexpr uint32 num_places = num_slots + 1;
    // take_dead starts from the overflow
    constexpr uint32 overflow_hint = num_slots;

    struct TestGraveyard {
        explicit TestGraveyard(uint64 num_elements) : elements(num_elements) {}

        void put_all_dead() {
            for (Element& element : elements) {
                view.put_dead(&element.entry, 0);
            }
        }

        Graveyard graveyard;
        GraveyardView view = GraveyardView::create(Memory::from(&graveyard));
        std::vector<Element> elements;
    };

    std::vector<Element*> take_all_dead(GraveyardView view, uint64 limit) {
        std::vector<Element*> taken;
        while (GraveyardEntry* entry = view.take_dead(0)) {
            taken.push_back(Element::from(entry));
            if (taken.size() > limit) {
                break;
            }
        }
        return taken;
    }

    std::vector<Element*> snatch_all_dying(GraveyardView view, uint64 limit) {
        std::vector<Element*> taken;
        for (GraveyardEntry* entry = view.snatch_dying(); entry; entry = view.next_dying(entry)) {
            taken.push_back(Element::from(entry));
            if (taken.size() > limit) {
                break;
            }
        }
        return taken;
    }

    void expect_unique(std::vector<Element*> elements) {
        std::ranges::sort(elements);
        EXPECT_EQ(std::ranges::adjacent_find(elements), elements.end()) << "element is duplicated";
    }
}

TEST(Graveyard, Empty) {
    TestGraveyard test{0};
    ASSERT_TRUE(test.view);
    for (uint32 hint : {0u, overflow_hint, 0xFFFFFFFFu}) {
        EXPECT_EQ(test.view.take_dead(hint), nullptr);
    }
    EXPECT_EQ(test.view.snatch_dying(), nullptr);
}

TEST(Graveyard, CreateInInvalidMemory) {
    alignas(Graveyard) char buffer[sizeof(Graveyard) * 2];
    testing::internal::CaptureStderr();
    EXPECT_FALSE(GraveyardView::create({}));
    EXPECT_FALSE(GraveyardView::create(Memory::from(buffer, sizeof(Graveyard) - 1)));
    EXPECT_FALSE(GraveyardView::create(Memory::from(buffer + 8, sizeof(Graveyard))));
    testing::internal::GetCapturedStderr();
}

TEST(GraveyardDeathTest, NullEntry) {
    TestGraveyard test{0};
    EXPECT_ASSERT(test.view.put_dead(nullptr, 0), "null entry");
    EXPECT_ASSERT(test.view.put_dying(nullptr), "null entry");
}

TEST(Graveyard, HintSelectsSlot) {
    TestGraveyard test{3};
    auto& elements = test.elements;
    test.view.put_dead(&elements[0].entry, 5);
    test.view.put_dead(&elements[1].entry, 5);
    test.view.put_dead(&elements[2].entry, num_slots - 1);
    EXPECT_EQ(test.graveyard.slots[5].entry, &elements[0].entry);
    EXPECT_EQ(test.graveyard.slots[6].entry, &elements[1].entry);
    EXPECT_EQ(test.graveyard.slots[num_slots - 1].entry, &elements[2].entry);
    EXPECT_EQ(test.view.take_dead(6), &elements[1].entry);
    // the search goes around
    EXPECT_EQ(test.view.take_dead(num_slots), &elements[0].entry);
    EXPECT_EQ(test.view.take_dead(0), &elements[2].entry);
    EXPECT_EQ(test.view.take_dead(0), nullptr);
}

TEST(Graveyard, OverflowIsSpreadOverEmptySlots) {
    TestGraveyard test{num_slots + 10};
    test.put_all_dead();
    EXPECT_NE(test.graveyard.incoming.entry, nullptr);
    for (uint32 hint : {1u, 4u, 9u}) {
        EXPECT_EQ(test.view.take_dead(hint), &test.elements[hint].entry);
    }
    ASSERT_NE(test.view.take_dead(overflow_hint), nullptr);
    for (GraveyardSlot& slot : test.graveyard.slots) {
        EXPECT_NE(slot.entry, nullptr);
    }
    EXPECT_EQ(test.graveyard.incoming.entry, nullptr);
    uint64 num_left = 0;
    for (GraveyardEntry* entry = test.graveyard.outgoing.entry; entry; entry = entry->next) {
        num_left++;
    }
    EXPECT_EQ(num_left, 6u);
    EXPECT_EQ(take_all_dead(test.view, test.elements.size()).size(), test.elements.size() - 4);
}

// The search of the tail must not walk over the whole list on every take. To detect that, the list is broken in the middle.
TEST(Graveyard, OverflowKeepsSkipPointer) {
    TestGraveyard test{num_slots + 100};
    test.put_all_dead();
    GraveyardEntry* last = &test.elements[num_slots].entry;
    GraveyardEntry* middle = &test.elements[num_slots + 50].entry;
    // the first take has to find the tail
    ASSERT_EQ(test.view.take_dead(overflow_hint), &test.elements[num_slots + 99].entry);
    GraveyardEntry* middle_next = std::exchange(middle->next, nullptr);
    for (uint32 i = 98; i > 51; i--) {
        ASSERT_EQ(test.view.take_dead(overflow_hint), &test.elements[num_slots + i].entry);
        ASSERT_EQ(test.graveyard.outgoing.entry->skip, last);
    }
    middle->next = middle_next;
    EXPECT_EQ(take_all_dead(test.view, test.elements.size()).size(), num_slots + 52);
}

// Elements are inspected and put back by one thread, nobody is forgotten even if all slots are always occupied.
TEST(Graveyard, EveryDeadElementIsInspected) {
    for (uint32 num_elements : {1u, num_slots, num_places, 100u}) {
        TestGraveyard test{num_elements};
        test.put_all_dead();
        uint32 hint = 0;
        for (uint round = 1; round <= 4; round++) {
            for (uint32 i = 0; i < num_places * num_elements * 2; i++, hint++) {
                GraveyardEntry* entry = test.view.take_dead(hint);
                ASSERT_NE(entry, nullptr);
                Element::from(entry)->num_owners++;
                test.view.put_dead(entry, hint);
            }
            for (Element& element : test.elements) {
                ASSERT_GE(element.num_owners, round) << num_elements;
            }
        }
        std::vector<Element*> taken = take_all_dead(test.view, num_elements);
        EXPECT_EQ(taken.size(), num_elements);
        expect_unique(taken);
    }
}

TEST(Graveyard, DyingElementsArePutBack) {
    constexpr uint64 num_elements = 50;
    TestGraveyard test{num_elements};
    for (Element& element : test.elements) {
        test.view.put_dying(&element.entry);
    }
    // every round half of the elements turns out to be dead
    uint64 num_dying = num_elements;
    while (num_dying) {
        uint64 num_snatched = 0;
        GraveyardEntry* entry = test.view.snatch_dying();
        EXPECT_EQ(test.view.snatch_dying(), nullptr);
        while (entry) {
            GraveyardEntry* next = test.view.next_dying(entry);
            if (num_snatched++ % 2) {
                test.view.put_dying(entry);
            } else {
                test.view.put_dead(entry, 0);
            }
            entry = next;
        }
        ASSERT_EQ(num_snatched, num_dying);
        num_dying /= 2;
    }
    std::vector<Element*> dead = take_all_dead(test.view, num_elements);
    EXPECT_EQ(dead.size(), num_elements);
    expect_unique(dead);
}

struct GraveyardStress : testing::TestWithParam<uint64> {};

INSTANTIATE_TEST_SUITE_P(NumElements, GraveyardStress, testing::Values(2, num_slots, 200));

// Every element is taken and put back a fixed number of times, then it is removed.
TEST_P(GraveyardStress, DeadElementsArePutBack) {
    constexpr uint num_threads = 8;
    const uint64 num_elements = GetParam();
    const uint64 num_takes = 1000000 / num_elements;

    TestGraveyard test{num_elements};
    test.put_all_dead();
    std::atomic<uint64> num_removed = 0;
    std::atomic<uint64> total_takes = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{60};
    run_threads(num_threads, [&](uint thread) {
        uint64 takes = 0;
        for (uint32 hint = thread; num_removed != num_elements && !testing::Test::HasFatalFailure(); hint++) {
            // nullptr does not mean that the graveyard is empty
            GraveyardEntry* entry = test.view.take_dead(hint);
            if (!entry) {
                ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "elements are lost";
                std::this_thread::yield();
                continue;
            }
            takes++;
            Element* element = Element::from(entry);
            ASSERT_EQ(element->owner, 0u);
            element->owner = thread + 1;
            bool finished = ++element->num_owners == num_takes;
            ASSERT_EQ(element->owner, thread + 1);
            element->owner = 0;
            if (finished) {
                num_removed++;
            } else {
                test.view.put_dead(entry, hint);
            }
        }
        total_takes += takes;
    });
    EXPECT_EQ(test.view.take_dead(0), nullptr);
    EXPECT_EQ(total_takes, num_elements * num_takes);
    for (Element& element : test.elements) {
        ASSERT_EQ(element.num_owners, num_takes);
    }
}

namespace {
    // Moves elements between all states: owned, dying, dead. Returns false if an element has two owners.
    // mark(owner, id) replaces the owner: processes need it to be atomic, threads need it to be plain to be checked by tsan.
    template<class Mark>
    bool churn(GraveyardView view, uint64 id, uint64 num_ops, Mark&& mark) {
        constexpr uint max_owned = 8;
        std::minstd_rand random{(uint32)id};
        GraveyardEntry* owned[max_owned];
        uint num_owned = 0;
        bool valid = true;

        auto acquire = [&](GraveyardEntry* entry) {
            valid &= mark(Element::from(entry)->owner, id) == 0;
        };
        auto put = [&](GraveyardEntry* entry, bool dying) {
            valid &= mark(Element::from(entry)->owner, 0) == id;
            if (dying) {
                view.put_dying(entry);
            } else {
                view.put_dead(entry, (uint32)random());
            }
        };
        for (uint64 i = 0; i < num_ops && valid; i++) {
            uint operation = random() % 8;
            if (operation == 0) {
                GraveyardEntry* entry = view.snatch_dying();
                while (entry) {
                    GraveyardEntry* next = view.next_dying(entry);
                    acquire(entry);
                    put(entry, random() % 4 == 0);
                    entry = next;
                }
            } else if (operation <= 4 && num_owned < max_owned) {
                if (GraveyardEntry* entry = view.take_dead((uint32)random())) {
                    acquire(entry);
                    owned[num_owned++] = entry;
                }
            } else if (num_owned) {
                put(owned[--num_owned], random() % 2);
            }
        }
        while (num_owned) {
            put(owned[--num_owned], false);
        }
        return valid;
    }

    uint64 mark_atomic(uint64& owner, uint64 id) {
        return std::atomic_ref{owner}.exchange(id);
    }

    uint64 mark_plain(uint64& owner, uint64 id) {
        return std::exchange(owner, id);
    }

    std::vector<Element*> take_everything(GraveyardView view, uint64 limit) {
        std::vector<Element*> taken = take_all_dead(view, limit);
        std::vector<Element*> dying = snatch_all_dying(view, limit);
        taken.insert(taken.end(), dying.begin(), dying.end());
        std::ranges::sort(taken);
        expect_unique(taken);
        return taken;
    }

    // graveyard and elements in shared memory
    struct SharedGraveyard {
        explicit SharedGraveyard(uint64 num_elements)
            : range{vmem_reserve(sizeof(Graveyard) + sizeof(Element) * num_elements, alignof(Graveyard), HeapSharing::Shared)},
              view{GraveyardView::create(Memory::from(range.ptr, sizeof(Graveyard)))},
              elements{(Element*)advance_ptr(range.ptr, sizeof(Graveyard))} {
            for (uint64 i = 0; i < num_elements; i++) {
                view.put_dead(&(new (&elements[i]) Element{})->entry, 0);
            }
        }

        SharedGraveyard(const SharedGraveyard&) = delete;
        SharedGraveyard& operator=(const SharedGraveyard&) = delete;

        ~SharedGraveyard() {
            vmem_release(range);
        }

        VMemRange range;
        GraveyardView view;
        Element* elements;
    };
}

TEST_P(GraveyardStress, ElementsMoveBetweenStates) {
    const uint64 num_elements = GetParam();
    TestGraveyard test{num_elements};
    test.put_all_dead();
    run_threads(8, [&](uint thread) {
        EXPECT_TRUE(churn(test.view, thread + 1, 300000, mark_plain)) << "element has two owners";
    });
    EXPECT_EQ(take_everything(test.view, num_elements).size(), num_elements) << "elements are lost";
}

TEST_P(GraveyardStress, ElementsMoveBetweenProcesses) {
    constexpr uint num_processes = 6;
    const uint64 num_elements = GetParam();
    SharedGraveyard test{num_elements};
    pid_t children[num_processes];
    for (uint i = 0; i < num_processes; i++) {
        children[i] = start_child([&] { return churn(test.view, i + 1, 200000, mark_atomic); });
    }
    for (pid_t child : children) {
        EXPECT_TRUE(wait_child(child)) << "element has two owners";
    }
    EXPECT_EQ(take_everything(test.view, num_elements).size(), num_elements) << "elements are lost";
}

// Elements may be lost, but those that are left are returned once and the graveyard works as before.
TEST_P(GraveyardStress, KilledProcesses) {
    constexpr uint num_rounds = 40;
    constexpr uint num_processes = 4;
    const uint64 num_elements = GetParam();
    std::minstd_rand random{42};
    for (uint round = 0; round < num_rounds; round++) {
        SharedGraveyard test{num_elements};
        pid_t children[num_processes];
        for (uint i = 0; i < num_processes; i++) {
            children[i] = start_child([&] {
                alarm(60); // do not outlive the test if it fails
                return churn(test.view, i + 1, ~(uint64)0, mark_atomic);
            });
            ASSERT_GT(children[i], 0);
        }
        usleep(1000 + random() % 3000);
        for (pid_t child : children) {
            kill(child, SIGKILL);
        }
        for (pid_t child : children) {
            int status = 0;
            ASSERT_EQ(waitpid(child, &status, 0), child);
            ASSERT_TRUE(WIFSIGNALED(status)) << "element has two owners";
        }

        std::vector<Element*> taken = take_everything(test.view, num_elements);
        for (Element* element : taken) {
            test.view.put_dead(&element->entry, 0);
        }
        ASSERT_EQ(take_everything(test.view, num_elements), taken);

        // lost elements have no owner anymore, so they can be put too
        for (uint64 i = 0; i < num_elements; i++) {
            test.elements[i] = {};
            test.view.put_dead(&test.elements[i].entry, (uint32)i);
        }
        EXPECT_TRUE(churn(test.view, 1, 1000, mark_atomic));
        ASSERT_EQ(take_everything(test.view, num_elements).size(), num_elements);
    }
}
