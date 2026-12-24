#pragma once

// Grow-only stack of indices: gives out every index of [initial top, limit) exactly once. The source of fresh nodes for
// a pool, released nodes are kept in an AtomicList.
//
// Traits:
// * LinkType   unsigned index.
// * null_link  LinkType, is not less than limit.
//
// Everything is relaxed: an index makes the caller the first owner of a node, there is nothing to synchronize with.
//
// Anyone may load top atomically. It only grows and never exceeds limit, so all indices below the loaded value have been
// given out. The value may be stale: it is guaranteed to cover only the calls of bump() that happen before the load.
// It tells nothing about the content of the nodes, their owners may have not initialized them yet.

#include <atomic>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    template<class Traits>
    struct AtomicBumpStackView {
        using LinkType = typename Traits::LinkType;

        static constexpr LinkType null_link = Traits::null_link;

        static_assert(UnsignedInteger<LinkType>);
        static_assert(std::atomic_ref<LinkType>::is_always_lock_free);
        static_assert(std::atomic_ref<LinkType>::required_alignment <= alignof(LinkType));

        // null_link if the stack is exhausted
        [[nodiscard]] LinkType bump() {
            CUW4_ASSERT(limit <= null_link, "invalid limit");

            std::atomic_ref top_ref{*top};
            LinkType top_old = top_ref.load(std::memory_order_relaxed);
            // not fetch_add: top must not exceed limit
            while (top_old < limit) {
                if (top_ref.compare_exchange_weak(top_old, top_old + 1, std::memory_order_relaxed)) {
                    return top_old;
                }
            }
            return null_link;
        }

        LinkType* top{}; // atomic
        LinkType limit{};
    };
}
