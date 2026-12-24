#pragma once

#include "cuw4/atomic/atomic_list.hpp"

namespace cuw4 {
    template<class Traits>
    template<class Backoff, class Ops>
    void AtomicListView<Traits>::push(LinkType node, Backoff&& backoff, Ops&& ops) {
        CUW4_ASSERT(node != null_link, "invalid node");

        std::atomic_ref head_ref{*head};
        // relaxed: the node behind the head is not accessed
        ListHead head_old = head_ref.load(std::memory_order_relaxed);
        while (true) {
            ops.set_next(node, head_old.next);
            ListHead head_new{head_old.version + 1, node};
            // release: publishes the node and its link
            if (head_ref.compare_exchange_weak(head_old, head_new, std::memory_order_release, std::memory_order_relaxed)) {
                return;
            }
            backoff();
        }
    }

    template<class Traits>
    template<class Backoff, class Ops>
    typename Traits::LinkType AtomicListView<Traits>::pop(Backoff&& backoff, Ops&& ops) {
        std::atomic_ref head_ref{*head};
        // acquire: the link of the node is read before the CAS
        ListHead head_old = head_ref.load(std::memory_order_acquire);
        while (head_old.next != null_link) {
            // stale if the node has been popped by someone else, the CAS fails then
            ListHead head_new{head_old.version + 1, ops.get_next(head_old.next)};
            // nothing is published here
            if (head_ref.compare_exchange_weak(head_old, head_new, std::memory_order_acquire, std::memory_order_acquire)) {
                return head_old.next;
            }
            backoff();
        }
        return null_link;
    }
}
