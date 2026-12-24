#pragma once

#include "cuw4/atomic/atomic_push_snatch_list.hpp"

namespace cuw4 {
    template<class Traits>
    template<class Backoff, class Ops>
    void AtomicPushSnatchList<Traits>::push(LinkType list_head, Backoff&& backoff, Ops&& ops) {
        if (list_head == null_link) {
            return;
        }

        LinkType list_tail = get_tail(list_head, ops);
        ops.set_skip(list_head, list_tail);

        std::atomic_ref head_ref{*head};
        // relaxed: the node behind the head is not accessed
        LinkType head_old = head_ref.load(std::memory_order_relaxed);
        while (true) {
            ops.set_next(list_tail, head_old);
            // release: publishes all nodes of the list
            if (head_ref.compare_exchange_weak(head_old, list_head, std::memory_order_release, std::memory_order_relaxed)) {
                return;
            }
            backoff();
        }
    }

    template<class Traits>
    typename Traits::LinkType AtomicPushSnatchList<Traits>::snatch() {
        std::atomic_ref head_ref{*head};
        // the list is empty most of the time, do not take the cacheline exclusively for nothing
        if (head_ref.load(std::memory_order_relaxed) == null_link) {
            return null_link;
        }
        return head_ref.exchange(null_link, std::memory_order_acquire);
    }

    template<class Traits>
    template<class Ops>
    typename Traits::LinkType AtomicPushSnatchList<Traits>::get_tail(LinkType list_head, Ops&& ops) {
        LinkType node = list_head;
        while (true) {
            LinkType next = ops.get_next(node);
            if (next == null_link) {
                return node;
            }
            LinkType skip = ops.get_skip(node);
            node = skip != node ? skip : next;
        }
    }
}
