#pragma once

// Graveyard: elements (tlas) that have lost their owners.
//
// * dying: the owner is about to die or is already dead. Taken all at once, whoever takes them finds out which ones are dead.
// * dead: there is no owner. Taken one by one to be cleaned or adopted. An element that is still needed is put back.
//
// An element embeds a GraveyardEntry. Entries belong to the graveyard while the element is in it, everything else is never
// touched. Every element is handed to exactly one taker, who sees everything written to the element before it was put.
//
// Dead elements are kept in several places:
//
//     slots                   an element each, taken and put with a single atomic operation
//     incoming -> outgoing    overflow, used if there are no empty slots. Two lists form a queue: elements are put to incoming
//                             and taken from outgoing. When outgoing is over, incoming takes its place.
//
// hint selects the place to start from. Whoever takes an element, inspects it and puts it back must increment the hint every
// time. Then all dead elements are reached: slots and the overflow are visited in turn, and the queue does not let recently
// inspected elements get ahead of the others. With a constant hint the same element would be returned again and again.
//
// Overflow lists are taken as a whole: the first element is kept, others are spread over empty slots, the rest is pushed back
// with its skip pointer preserved. So the search of the tail, which push needs, passes every element once, not once per take:
// n elements are taken in O(n).
//
// All operations are lock-free and called by any thread. An element that is being moved by one thread is invisible to others:
// take_dead and snatch_dying may return nullptr although the graveyard is not empty.
//
// Processes: a graveyard in shared memory is used by all processes that see it and the elements at the same addresses.
// A process may be killed at any point. The graveyard stays valid, but these elements are never returned by it again:
// * put_dead, put_dying: the element that is being put;
// * take_dead: the element that is being taken, and if it comes from the overflow, everything that was in the list. This lasts
//   only until the rest is pushed back;
// * snatch_dying: all elements that were taken and not put anywhere yet.

#include "cuw4/atomic/atomic_push_snatch_list.hpp"
#include "cuw4/base/conf.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    inline constexpr uint32 conf_graveyard_slots = 16;

    struct GraveyardEntry {
        GraveyardEntry* next{};
        GraveyardEntry* skip{};
    };

    struct GraveyardTraits {
        using LinkType = GraveyardEntry*;

        static constexpr LinkType null_link = nullptr;
    };

    struct GraveyardOps {
        GraveyardEntry* get_next(GraveyardEntry* entry) {
            return entry->next;
        }

        void set_next(GraveyardEntry* entry, GraveyardEntry* next) {
            entry->next = next;
        }

        GraveyardEntry* get_skip(GraveyardEntry* entry) {
            return entry->skip;
        }

        void set_skip(GraveyardEntry* entry, GraveyardEntry* skip) {
            entry->skip = skip;
        }
    };

    struct alignas(conf_cacheline) GraveyardSlot {
        GraveyardEntry* entry{}; // atomic, a single element or the head of a list
    };

    struct Graveyard {
        GraveyardSlot slots[conf_graveyard_slots]{};
        GraveyardSlot incoming{};
        GraveyardSlot outgoing{};
        GraveyardSlot dying{};
    };

    struct GraveyardView {
        // falsy view if the memory is invalid
        static GraveyardView create(Memory memory);

        void put_dead(GraveyardEntry* entry, uint32 hint);
        // nullptr if nothing is found
        [[nodiscard]] GraveyardEntry* take_dead(uint32 hint);

        void put_dying(GraveyardEntry* entry);
        // Takes all dying elements, nullptr if there are none. The caller iterates over them with next_dying.
        [[nodiscard]] GraveyardEntry* snatch_dying();
        // The next element of a snatched list. Must be called before the element is put back or given to someone else.
        static GraveyardEntry* next_dying(const GraveyardEntry* entry);

        explicit operator bool() const {
            return graveyard;
        }

        Graveyard* graveyard{};

    private:
        using List = AtomicPushSnatchList<GraveyardTraits>;

        static bool try_put_(GraveyardSlot& slot, GraveyardEntry* entry);
        static GraveyardEntry* take_(GraveyardSlot& slot);
        static void push_(GraveyardSlot& list, GraveyardEntry* entry);
        static GraveyardEntry* detach_rest_(GraveyardEntry* list_head);
        GraveyardEntry* take_overflow_();
    };
}

#include "cuw4/core/graveyard.impl.hpp"
