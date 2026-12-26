#pragma once

// Retire-reclaim: a lock-free way to give memory back to the thread that owns it.
//
// Resources form a hierarchy, a parent is split into children:
//
//     root (tla) <- arena <- allocation
//     root (tla) <- segment pool <- slot of a segment <- allocation
//
// A resource lives as long as any of its children is in use, the root outlives everything. Only the owner of the root works
// with the resources directly. Other threads retire what they free, the owner reclaims it later.
//
// Every parent has a RetireReclaimPtr, an atomic word that holds the retired flag and the retired content:
// * the head of the list of retired children (chunks of a root, slots of a segment pool, allocations of a slot), or
// * the amount of retired data, if there is no need to tell children apart (bytes of an arena).
// A parent that knows its children by numbers may pack a list of them into the data, see segment_retire.hpp.
//
// Retire, any thread:
// 1. Add the child to the word of its parent and raise the flag. The previous value of the word is returned.
// 2. The flag was raised: the parent is already on its way to the owner. Stop. The parent must not be accessed anymore,
//    the owner may have released it.
// 3. The flag was not raised: this thread and nobody else retires the parent, repeat from 1 one level closer to the root.
//    The parent stays alive meanwhile: the owner cannot see all of its children as free before it reclaims the parent.
//
// Reclaim, the owner:
// 1. Take the list from the root, keep the flag of the root (reclaim).
// 2. For every child in the list: read the link to the next one, then take the content and reset the flag (reclaim_reset).
//    The order matters: as soon as the flag is reset, another thread may retire the child again and overwrite the link.
// 3. Children that are not in use anymore are released, the others are left as they are, they will be retired again.
// A child may be left for later in a private list. Its flag stays raised, so it only accumulates content.
// Only resources taken from the list of the parent are reclaimed. A raised flag alone does not mean that the resource is in
// the list: the retiring thread may be between steps 1 and 3.
//
// The flag as a lock: it is raised by exactly one retiring thread, which gets the exclusive right to retire the resource.
// The owner keeps the flag of the root raised all the time, so nobody else ever becomes responsible for the root.
// To give this responsibility away the owner reclaims until try_reset succeeds. The thread that raises the flag then takes over.
//
// Contract:
// * a child is retired by one thread at a time, exactly once until it is reclaimed;
// * reclaim, reclaim_reset and try_reset are called by one thread at a time, the flag must be raised (critical check);
// * the content is either a list or an amount, never both.
//
// Memory orders:
// * retire is a release: accesses to the child happen before the owner reclaims it. Retires that follow are read-modify-write
//   operations, they continue the release sequence, so the owner synchronizes with every one of them, not only with the last.
// * retire is an acquire: the thread that raises the flag sees everything that was done before the flag was reset.
// * reclaim is an acquire, it gives nothing to others because the flag stays raised.
// * reclaim_reset is both, try_reset is a release: there is no content, so there is nothing to acquire.

#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    // Value of the word. The flag is the lowest bit, so pointers must be aligned at least to 2.
    struct RetireReclaimPtr {
        static constexpr uint64 retired_flag = 1;

        static RetireReclaimPtr from_ptr(const void* ptr, bool retired);
        static RetireReclaimPtr from_data(uint64 amount, bool retired);

        bool retired() const {
            return raw & retired_flag;
        }

        bool has_content() const {
            return raw & ~retired_flag;
        }

        template<class T = void>
        T* ptr() const {
            return (T*)(raw & ~retired_flag);
        }

        uint64 data() const {
            return raw >> 1;
        }

        uint64 raw{};
    };

    struct RetireReclaimView {
        // takes the content, keeps the retired flag
        [[nodiscard]] RetireReclaimPtr reclaim();

        // takes the content, resets the flag
        [[nodiscard]] RetireReclaimPtr reclaim_reset();

        // resets the flag if there is no content
        [[nodiscard]] bool try_reset();

        // Both raise the flag and return the previous value.
        // ops.set_next(void* resource, void* next) links the resource, it may be called several times.
        template<class Backoff, class Ops>
        [[nodiscard]] RetireReclaimPtr retire_ptr(void* resource, Backoff&& backoff, Ops&& ops);

        template<class Backoff>
        [[nodiscard]] RetireReclaimPtr retire_data(uint64 amount, Backoff&& backoff);

        // Same for any other data: uint64 update(uint64 data) returns what the word has to hold instead, it may be called several times.
        template<class Backoff, class Update>
        [[nodiscard]] RetireReclaimPtr retire_update(Backoff&& backoff, Update&& update);

        // Is there any content. Only a hint: may be called by any thread, does not synchronize with anything.
        bool any_retired() const;

        RetireReclaimPtr* entry{}; // atomic
    };
}

#include "cuw4/core/retire_reclaim.impl.hpp"
