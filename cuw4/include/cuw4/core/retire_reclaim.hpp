#pragma once

// Retire-reclaim: a lock-free way to give memory back to the thread that owns it.
//
// Resources form a hierarchy, a parent is split into children:
//
//     root (tla) <- arena <- allocation
//     root (tla) <- segment pool <- segment <- allocation
//
// A resource lives as long as any of its children is in use, the root outlives everything. Only the owner of the root works
// with the resources directly. Other threads retire what they free, the owner reclaims it later.
//
// Every parent has a RetireReclaimPtr, an atomic word that holds the retired content:
// * the head of the list of retired children (chunks of a root, segments, allocations of a segment), or
// * the amount of retired data, if there is no need to tell children apart (bytes of an arena).
// A parent that knows its children by numbers may pack a list of them into the data, see segment_retire.hpp.
// The parent is retired if the word is not zero.
//
// The word is changed by one atomic operation, so exactly one thread sees that it was zero before:
// * A list, packed or not, is changed by a loop with compare-and-swap. The word also has a flag in its lowest bit, it is raised
//   together with the first child. A word with an empty list and the raised flag is retired: this is how the owner takes the
//   list and keeps the parent for itself.
// * An amount is never zero, so it needs no flag and a single fetch_add is enough, it cannot fail. The flag must not be a separate
//   operation: between the two of them another thread could retire the parent and the owner could release it.
//
// Retire, any thread:
// 1. Add the child to the word of its parent. The previous value of the word is returned.
// 2. The parent was retired: it is already on its way to the owner. Stop. The parent must not be accessed anymore,
//    the owner may have released it.
// 3. The parent was not retired: this thread and nobody else retires the parent, repeat from 1 one level closer to the root.
//    The parent stays alive meanwhile: the owner cannot see all of its children as free before it reclaims the parent.
//
// Reclaim, the owner:
// 1. Take the list from the root, the root stays retired (reclaim).
// 2. For every child in the list: read the link to the next one, then take the content and reset the word (reclaim_reset).
//    The order matters: as soon as the word is reset, another thread may retire the child again and overwrite the link.
// 3. Children that are not in use anymore are released, the others are left as they are, they will be retired again.
// A child may be left for later in a private list. Its word is not reset, so it stays retired and only accumulates content.
// Only resources taken from the list of the parent are reclaimed. A word that is not zero does not mean that the resource is in
// the list: the retiring thread may be between steps 1 and 3.
//
// The word as a lock: exactly one retiring thread finds it zero and gets the exclusive right to retire the resource.
// The owner keeps the root retired all the time, so nobody else ever becomes responsible for the root.
// To give this responsibility away the owner reclaims until try_reset succeeds. The next thread that retires something takes over.
//
// Contract:
// * a child is retired by one thread at a time, exactly once until it is reclaimed;
// * reclaim, reclaim_reset and try_reset are called by one thread at a time, the resource must be retired (critical check);
// * the content is either a list or an amount, never both;
// * an amount is not zero (critical check): the resource would look as if it was not retired;
// * the sum of amounts is less than 2^63. It is only asserted: bytes of an arena are far below that.
//
// Memory orders:
// * retire is a release: accesses to the child happen before the owner reclaims it. Retires that follow are read-modify-write
//   operations, they continue the release sequence, so the owner synchronizes with every one of them, not only with the last.
// * retire is an acquire: the thread that finds the word zero sees everything that was done before the word was reset.
// * reclaim is an acquire, it gives nothing to others because the resource stays retired.
// * reclaim_reset is both, try_reset is a release: there is no content, so there is nothing to acquire.

#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    // Value of the word. The flag is the lowest bit, so pointers must be aligned at least to 2.
    struct RetireReclaimPtr {
        static constexpr uint64 retired_flag = 1;

        static RetireReclaimPtr from_ptr(const void* ptr, bool flag);
        static RetireReclaimPtr from_data(uint64 amount, bool flag);

        // the flag or any content
        bool retired() const {
            return raw != 0;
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
        // takes the content, the resource stays retired
        [[nodiscard]] RetireReclaimPtr reclaim();

        // takes the content, the resource is not retired anymore
        [[nodiscard]] RetireReclaimPtr reclaim_reset();

        // the resource is not retired anymore if there is no content
        [[nodiscard]] bool try_reset();

        // Both return the previous value: if it is not retired, the caller has to retire the resource.
        // ops.set_next(void* resource, void* next) links the resource, it may be called several times.
        template<class Backoff, class Ops>
        [[nodiscard]] RetireReclaimPtr retire_ptr(void* resource, Backoff&& backoff, Ops&& ops);

        // one atomic operation, the amount must not be zero
        [[nodiscard]] RetireReclaimPtr retire_data(uint64 amount);

        // Same for any other data: uint64 update(uint64 data) returns what the word has to hold instead, it may be called several times.
        template<class Backoff, class Update>
        [[nodiscard]] RetireReclaimPtr retire_update(Backoff&& backoff, Update&& update);

        // Is there any content. Only a hint: may be called by any thread, does not synchronize with anything.
        bool any_retired() const;

        RetireReclaimPtr* entry{}; // atomic
    };
}

#include "cuw4/core/retire_reclaim.impl.hpp"
