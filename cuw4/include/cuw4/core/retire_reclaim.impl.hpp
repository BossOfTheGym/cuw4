#pragma once

#include <atomic>

#include "cuw4/base/assert.hpp"
#include "cuw4/core/retire_reclaim.hpp"

namespace cuw4 {
    static_assert(std::atomic_ref<RetireReclaimPtr>::is_always_lock_free);
    static_assert(std::atomic_ref<RetireReclaimPtr>::required_alignment == alignof(RetireReclaimPtr));

    inline RetireReclaimPtr RetireReclaimPtr::from_ptr(const void* ptr, bool retired) {
        CUW4_ASSERT(!((uint64)ptr & retired_flag), "pointer is not aligned");
        return {(uint64)ptr | (uint64)retired};
    }

    inline RetireReclaimPtr RetireReclaimPtr::from_data(uint64 amount, bool retired) {
        CUW4_ASSERT(amount <= ~uint64{} >> 1, "amount does not fit");
        return {amount << 1 | (uint64)retired};
    }

    // An exchange is enough for both kinds of reclaim: the flag is known to be raised and nobody else can reset it,
    // so the new value does not depend on the old one.
    inline RetireReclaimPtr RetireReclaimView::reclaim() {
        auto old_value = std::atomic_ref{*entry}.exchange(RetireReclaimPtr::from_ptr(nullptr, true), std::memory_order_acquire);
        CUW4_CHECK(old_value.retired(), "reclaim of a resource that is not retired");
        return old_value;
    }

    inline RetireReclaimPtr RetireReclaimView::reclaim_reset() {
        auto old_value = std::atomic_ref{*entry}.exchange(RetireReclaimPtr{}, std::memory_order_acq_rel);
        CUW4_CHECK(old_value.retired(), "reclaim of a resource that is not retired");
        return old_value;
    }

    inline bool RetireReclaimView::try_reset() {
        auto expected = RetireReclaimPtr::from_ptr(nullptr, true);
        bool reset = std::atomic_ref{*entry}.compare_exchange_strong(
            expected, RetireReclaimPtr{}, std::memory_order_release, std::memory_order_relaxed
        );
        CUW4_CHECK(expected.retired(), "reset of a resource that is not retired");
        return reset;
    }

    // There is no ABA problem: the content is only pushed to or taken as a whole, so an equal head is always a valid next.
    template<class Backoff, class Ops>
    RetireReclaimPtr RetireReclaimView::retire_ptr(void* resource, Backoff&& backoff, Ops&& ops) {
        std::atomic_ref ref{entry->raw};
        uint64 old_value = ref.load(std::memory_order_relaxed);
        const uint64 new_value = RetireReclaimPtr::from_ptr(resource, true).raw;
        while (true) {
            ops.set_next(resource, RetireReclaimPtr{old_value}.ptr());
            if (ref.compare_exchange_weak(old_value, new_value, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return {old_value};
            }
            backoff();
        }
    }

    template<class Backoff>
    RetireReclaimPtr RetireReclaimView::retire_data(uint64 amount, Backoff&& backoff) {
        return retire_update(backoff, [&](uint64 data) { return data + amount; });
    }

    template<class Backoff, class Update>
    RetireReclaimPtr RetireReclaimView::retire_update(Backoff&& backoff, Update&& update) {
        std::atomic_ref ref{entry->raw};
        uint64 old_value = ref.load(std::memory_order_relaxed);
        while (true) {
            const uint64 new_value = RetireReclaimPtr::from_data(update(RetireReclaimPtr{old_value}.data()), true).raw;
            if (ref.compare_exchange_weak(old_value, new_value, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return {old_value};
            }
            backoff();
        }
    }

    inline bool RetireReclaimView::any_retired() const {
        return std::atomic_ref{*entry}.load(std::memory_order_relaxed).has_content();
    }
}
