#pragma once

#include <atomic>
#include <new>

#include "cuw4/base/assert.hpp"
#include "cuw4/core/arena_shadow.hpp"

namespace cuw4 {
    static_assert(std::atomic_ref<ArenaShadowEntry>::is_always_lock_free);
    static_assert(std::atomic_ref<ArenaShadowEntry>::required_alignment <= alignof(ArenaShadow));

    inline ArenaShadowView ArenaShadowView::create(Memory memory) {
        if (CUW4_FAILS(memory.fits(sizeof(ArenaShadow) + sizeof(ArenaShadowEntry), alignof(ArenaShadow)), "invalid shadow memory")) {
            return {};
        }
        uint64 capacity = (memory.size - sizeof(ArenaShadow)) / sizeof(ArenaShadowEntry);
        return {new (memory.ptr) ArenaShadow{.count = 0, .capacity = capacity}};
    }

    inline void ArenaShadowView::record_alloc(uint64 rel_addr, uint64 size) {
        CUW4_CHECK(!full(), "no place for a record");
        CUW4_ASSERT(!(rel_addr >> 31) && !(size >> 31), "allocation does not fit into a record");

        std::atomic_ref count_ref{shadow->count};
        uint64 count = count_ref.load(std::memory_order_relaxed);
        ArenaShadowEntry* entries = shadow->entries();
        CUW4_ASSERT(
            !count || std::atomic_ref{entries[count - 1]}.load(std::memory_order_relaxed).rel_addr < rel_addr,
            "records are not in ascending order"
        );
        ArenaShadowEntry entry{.rel_addr = rel_addr, .size = size, .in_use = 1, .reserved = 0};
        std::atomic_ref{entries[count]}.store(entry, std::memory_order_relaxed);
        count_ref.store(count + 1, std::memory_order_release);
    }

    inline ArenaShadowStatus ArenaShadowView::record_free(uint64 rel_addr, uint64 size) {
        using enum ArenaShadowStatus;

        uint64 count = std::atomic_ref{shadow->count}.load(std::memory_order_acquire);
        ArenaShadowEntry* entries = shadow->entries();
        // the first record that is not below rel_addr
        uint64 first = 0;
        uint64 last = count;
        while (first < last) {
            uint64 middle = first + (last - first) / 2;
            if (std::atomic_ref{entries[middle]}.load(std::memory_order_relaxed).rel_addr < rel_addr) {
                first = middle + 1;
            } else {
                last = middle;
            }
        }
        if (first == count) {
            return InvalidFree;
        }

        std::atomic_ref entry_ref{entries[first]};
        ArenaShadowEntry entry = entry_ref.load(std::memory_order_relaxed);
        if (entry.rel_addr != rel_addr) {
            return InvalidFree;
        }
        if (!entry.in_use) {
            return DoubleFree;
        }
        if (entry.size != size) {
            return SizeMismatch;
        }
        ArenaShadowEntry freed_entry = entry;
        freed_entry.in_use = 0;
        // a record in use is changed only by a free, so a failure means that another one was faster
        bool freed = entry_ref.compare_exchange_strong(entry, freed_entry, std::memory_order_relaxed);
        return freed ? Ok : DoubleFree;
    }

    inline bool ArenaShadowView::full() const {
        return std::atomic_ref{shadow->count}.load(std::memory_order_relaxed) == shadow->capacity;
    }

    inline void ArenaShadowView::reset() {
        std::atomic_ref{shadow->count}.store(0, std::memory_order_relaxed);
    }
}
