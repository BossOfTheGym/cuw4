#pragma once

// Lock-free LIFO list of nodes that are identified by indices.
//
// Traits:
// * LinkType   unsigned index of a node, 32 bits.
// * null_link  LinkType, is not an index of any node.
//
// Ops, access to the links of the nodes:
// * void set_next(LinkType node, LinkType next)
// * LinkType get_next(LinkType node)
// Both must be atomic, relaxed order is enough.
//
// Backoff is called between attempts.
//
// Ownership:
// * Only the owner of a node pushes it. push() gives the node away, pop() makes the caller its only owner.
// * Everything written to a node before push() is visible to the one who popped it. This is true for any push() that
//   precedes the pop(), not only for the last one: the head is modified only by read-modify-write operations, so they
//   all belong to the release sequence of that push().
// * pop() may read the link of a node that has already been popped by someone else. So the memory of the links must stay
//   readable as long as the list is used, and the owner of a popped node must access its link only atomically. The rest
//   of the node is never touched.
//
// A thread killed in the middle of an operation leaves the list valid, at most the node it was pushing or popping is
// lost.
//
// ABA: pop() reads (head, head->next) and then replaces the head. The head could have been popped and pushed back in
// between with another next. To detect that, every modification of the head increments its version. The stale next is
// discarded with the failed CAS. The version has 32 bits, so the protection is not absolute: it fails if a thread sleeps
// between the read and the CAS for exactly k * 2^32 modifications and finds the same node at the head. This is
// considered impossible in practice.

#include <atomic>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    // empty list by default
    template<class Traits>
    struct alignas(2 * sizeof(typename Traits::LinkType)) AtomicListHead {
        typename Traits::LinkType version{};
        typename Traits::LinkType next = Traits::null_link;
    };

    template<class Traits>
    struct AtomicListView {
        using LinkType = typename Traits::LinkType;
        using ListHead = AtomicListHead<Traits>;

        static constexpr LinkType null_link = Traits::null_link;

        static_assert(UnsignedInteger<LinkType> && sizeof(LinkType) == sizeof(uint32), "version must have exactly 32 bits");
        static_assert(std::atomic_ref<ListHead>::is_always_lock_free);
        static_assert(std::atomic_ref<ListHead>::required_alignment <= alignof(ListHead));

        template<class Backoff, class Ops>
        void push(LinkType node, Backoff&& backoff, Ops&& ops);

        // null_link if the list is empty
        template<class Backoff, class Ops>
        [[nodiscard]] LinkType pop(Backoff&& backoff, Ops&& ops);

        ListHead* head{}; // atomic
    };
}

#include "cuw4/atomic/atomic_list.impl.hpp"
