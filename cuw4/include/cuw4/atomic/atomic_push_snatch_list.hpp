#pragma once

// Lock-free singly linked list of pointers. Whole lists are pushed, the entire content is taken at once, a separate node
// cannot be popped.
//
// Traits:
// * LinkType   pointer to a node.
// * null_link  LinkType, no node.
//
// Ops, access to the two links of a node:
// * LinkType get_next(LinkType node), void set_next(LinkType node, LinkType next)
// * LinkType get_skip(LinkType node), void set_skip(LinkType node, LinkType skip)
// Plain accesses are enough.
//
// Backoff is called between attempts of push().
//
// Ownership:
// * push() gives all nodes of the pushed list away, the caller must not access them afterwards.
// * snatch() makes the caller the only owner of all nodes it returns, nobody else reads them. Nodes are linked by next,
//   the last one has next == null_link, the most recently pushed list goes first.
// * Everything written to a node before push() is visible to the one who snatched it, no matter how many pushes were in
//   between: the head is modified only by read-modify-write operations, so they all belong to the release sequence of
//   that push().
// * There is no ABA problem: push() never reads the nodes behind the head. If the head is the same again, it is a
//   correct next.
//
// A thread killed in the middle of an operation leaves the list valid, at most the nodes it was pushing or snatching are
// lost.
//
// What can be pushed:
// * a single node with next == null_link, its skip does not matter;
// * a list returned by snatch() or any tail part of it. So the way to take one node is to snatch, keep the first node
//   and push the rest, which begins at its next. Any other part has to be pushed node by node.
//
// Skip pointers: to link a pushed list with the content push() has to find its last node. skip of a node is a hint, it
// points to the node itself (no hint) or to any node after it, so it is never worse than next. push() makes skip of the
// first node point to the last one, therefore a list that has been pushed once is passed over in two steps when it
// becomes a part of a bigger one:
//
//      pushed list 2     pushed list 1
//      A -> B -> C  ->   D -> E -> F -> null        next
//      A ------> C       D ------> F                skip
//
// skip of the last node is not used while it is the last one.

#include <atomic>

#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    template<class Traits>
    struct AtomicPushSnatchList {
        using LinkType = typename Traits::LinkType;

        static constexpr LinkType null_link = Traits::null_link;

        static_assert(std::atomic_ref<LinkType>::is_always_lock_free);
        static_assert(std::atomic_ref<LinkType>::required_alignment <= alignof(LinkType));

        // null_link is allowed, does nothing
        template<class Backoff, class Ops>
        void push(LinkType list_head, Backoff&& backoff, Ops&& ops);

        // null_link if the list is empty
        [[nodiscard]] LinkType snatch();

        // the last node of a list owned by the caller
        template<class Ops>
        static LinkType get_tail(LinkType list_head, Ops&& ops);

        LinkType* head{}; // atomic, null_link if the list is empty
    };
}

#include "cuw4/atomic/atomic_push_snatch_list.impl.hpp"
