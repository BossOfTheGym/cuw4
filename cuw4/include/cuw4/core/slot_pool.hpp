#pragma once

// Slot pool: a fixed number of equally sized slots, each one is committed when it is allocated for the first time.
//
// * Released slots are kept in an AtomicList and are preferred, fresh ones are given out by an AtomicBumpStack.
// * A slot is never decommitted: anyone may read it at any time, also when it is free or belongs to someone else. Data that is
//   read this way must be accessed atomically.
// * A slot is zeroed when it is allocated for the first time. After that the pool never touches its content, the next owner
//   gets what the previous one has left and sees everything it has written.
// * If a commit fails the slot goes to the list of released slots and the commit is repeated the next time it is taken.
//
// Threads: everything but create is called by any thread. allocate makes the caller the only owner of a slot, deallocate gives
// the slot away.
//
// Processes: a pool in shared memory is used by all processes that see it at the same address. A process may be killed at any
// point, the pool stays valid. Two kinds of slots are not released then:
// * slots the process owned. The user finds them by looking through slot(i), i < used_bound(), and has to tell by the content
//   that the owner is dead.
// * at most one slot per thread that was inside of allocate or deallocate. It is lost: it either is not committed, then slot()
//   returns nullptr for it forever, or looks like a free one.

#include "cuw4/atomic/atomic_bump_stack.hpp"
#include "cuw4/atomic/atomic_list.hpp"
#include "cuw4/base/conf.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/sys/heap_sharing.hpp"

namespace cuw4 {
    struct SlotPoolTraits {
        using LinkType = uint32;

        static constexpr LinkType null_link = 0xFFFFFFFF;
    };

    struct SlotLink {
        uint32 next{};      // atomic
        uint32 committed{}; // atomic, set once by the owner of the slot
    };

    struct SlotLinkOps {
        void set_next(uint32 index, uint32 next);
        uint32 get_next(uint32 index);

        SlotLink* links{};
    };

    struct SlotPoolConfig {
        uint64 slot_size{}; // multiple of the page
        uint64 capacity{};
        HeapSharing sharing{};
        void* slots{};      // reserved memory that has never been committed, slot_size * capacity, aligned to the page
        void* links{};      // committed and zeroed memory, slot_pool_links_size(capacity), aligned to SlotLink
    };

    struct SlotPool {
        SlotPoolConfig config{}; // immutable
        alignas(conf_cacheline) AtomicListHead<SlotPoolTraits> free_slots{}; // atomic
        uint32 top{}; // atomic
    };

    constexpr uint64 slot_pool_links_size(uint64 capacity) {
        return capacity * sizeof(SlotLink);
    }

    struct SlotPoolView {
        // Falsy view if the config is invalid.
        static SlotPoolView create(Memory memory, const SlotPoolConfig& config);

        // nullptr if the pool is exhausted or the commit has failed
        [[nodiscard]] void* allocate();
        void deallocate(void* slot);

        // aborts if the pointer is not the beginning of a slot
        uint32 index(const void* slot) const;
        // Any index is allowed. nullptr if the slot is not committed yet, even if it is being allocated right now.
        void* slot(uint32 index) const;
        // Slots with a greater or equal index have never been used. The value may be stale, it only grows.
        uint32 used_bound() const;

        explicit operator bool() const {
            return pool;
        }

        SlotPool* pool{};

    private:
        SlotLink* links_() const;
        void* slot_ptr_(uint32 index) const;
        void push_free_(uint32 index);
    };
}

#include "cuw4/core/slot_pool.impl.hpp"
