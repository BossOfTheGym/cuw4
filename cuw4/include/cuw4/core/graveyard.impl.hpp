#pragma once

#include <atomic>
#include <new>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/backoff.hpp"
#include "cuw4/core/graveyard.hpp"

namespace cuw4 {
    inline GraveyardView GraveyardView::create(Memory memory) {
        if (CUW4_FAILS(memory.fits<Graveyard>(), "invalid memory")) {
            return {};
        }
        return {new (memory.ptr) Graveyard{}};
    }

    inline void GraveyardView::put_dead(GraveyardEntry* entry, uint32 hint) {
        CUW4_ASSERT(entry, "null entry");
        for (uint32 i = 0; i < conf_graveyard_slots; i++) {
            if (try_put_(graveyard->slots[(hint % conf_graveyard_slots + i) % conf_graveyard_slots], entry)) {
                return;
            }
        }
        push_(graveyard->incoming, entry);
    }

    inline GraveyardEntry* GraveyardView::take_dead(uint32 hint) {
        // the overflow is one more place after the slots
        constexpr uint32 num_places = conf_graveyard_slots + 1;
        for (uint32 i = 0; i < num_places; i++) {
            uint32 place = (hint % num_places + i) % num_places;
            GraveyardEntry* entry = place < conf_graveyard_slots ? take_(graveyard->slots[place]) : take_overflow_();
            if (entry) {
                return entry;
            }
        }
        return nullptr;
    }

    inline void GraveyardView::put_dying(GraveyardEntry* entry) {
        CUW4_ASSERT(entry, "null entry");
        push_(graveyard->dying, entry);
    }

    inline GraveyardEntry* GraveyardView::snatch_dying() {
        return take_(graveyard->dying);
    }

    inline GraveyardEntry* GraveyardView::next_dying(const GraveyardEntry* entry) {
        return entry->next;
    }

    inline bool GraveyardView::try_put_(GraveyardSlot& slot, GraveyardEntry* entry) {
        std::atomic_ref ref{slot.entry};
        GraveyardEntry* expected = nullptr;
        // Slots are occupied most of the time when this matters, do not take the cacheline exclusively for nothing.
        // release: publishes the element
        return !ref.load(std::memory_order_relaxed)
            && ref.compare_exchange_strong(expected, entry, std::memory_order_release, std::memory_order_relaxed);
    }

    // a slot is a list with at most one element
    inline GraveyardEntry* GraveyardView::take_(GraveyardSlot& slot) {
        return List{&slot.entry}.snatch();
    }

    inline void GraveyardView::push_(GraveyardSlot& list, GraveyardEntry* entry) {
        entry->next = nullptr;
        List{&list.entry}.push(entry, SimpleBackoff{}, GraveyardOps{});
    }

    // Everything after the first element. If the skip of the first one leads further than to itself it is valid for the next one
    // too. It is not worse than the own skip of the next one: it points to the end of a list which both of them were pushed with.
    inline GraveyardEntry* GraveyardView::detach_rest_(GraveyardEntry* list_head) {
        GraveyardEntry* rest = list_head->next;
        if (rest && list_head->skip != list_head) {
            rest->skip = list_head->skip;
        }
        return rest;
    }

    inline GraveyardEntry* GraveyardView::take_overflow_() {
        GraveyardEntry* taken = take_(graveyard->outgoing);
        if (!taken) {
            taken = take_(graveyard->incoming);
        }
        if (!taken) {
            return nullptr;
        }
        GraveyardEntry* rest = detach_rest_(taken);
        for (uint32 i = 0; i < conf_graveyard_slots && rest; i++) {
            // must be read before the element is given away
            GraveyardEntry* next = detach_rest_(rest);
            if (try_put_(graveyard->slots[i], rest)) {
                rest = next;
            }
        }
        List{&graveyard->outgoing.entry}.push(rest, SimpleBackoff{}, GraveyardOps{});
        return taken;
    }
}
