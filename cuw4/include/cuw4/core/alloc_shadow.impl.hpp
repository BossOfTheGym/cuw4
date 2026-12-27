#pragma once

#include <atomic>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/raw_message.hpp"
#include "cuw4/core/alloc_shadow.hpp"

namespace cuw4 {
    static_assert(std::atomic_ref<AllocRecord>::is_always_lock_free);
    static_assert(std::atomic_ref<AllocRecord>::required_alignment <= alignof(AllocRecord));

    // Messages are out of line: the checks are a part of the hot path of whoever uses the shadow.

    [[noreturn, gnu::cold, gnu::noinline]] inline void abort_invalid_free_(const void* ptr, uint64 size, AllocRecord previous) {
        RawMessage message;
        message.append("free of ").append(ptr).append(", size ").append(size).append(" is rejected by the allocation shadow");
        if (previous.state == AllocState::InUse) {
            message.append(", allocated size is ").append((uint64)previous.size);
        }
        warn(message.text());
        switch (previous.state) {
            case AllocState::InUse: CUW4_ABORT("size mismatch: memory was allocated with another size");
            case AllocState::Freed: CUW4_ABORT("double free: memory is already freed");
            default: CUW4_ABORT("invalid free: there is no allocation at this address");
        }
    }

    [[noreturn, gnu::cold, gnu::noinline]] inline void abort_invalid_alloc_(const void* ptr, uint64 size, AllocRecord previous) {
        RawMessage message;
        message.append("allocation of ").append(ptr).append(", size ").append(size)
            .append(" is rejected by the allocation shadow, allocated size is ").append((uint64)previous.size);
        warn(message.text());
        CUW4_ABORT("memory that is in use is given out again");
    }

    inline AllocShadowView AllocShadowView::create(Memory memory, Memory table) {
        if (CUW4_FAILS(memory && is_aligned(memory.size, conf_min_alignment), "invalid memory")
            || CUW4_FAILS(table.fits(alloc_shadow_size(memory.size), alignof(AllocRecord)), "invalid memory of the allocation shadow")) {
            return {};
        }
        return {memory.ptr, (AllocRecord*)table.ptr};
    }

    inline AllocRecord& AllocShadowView::record_(const void* ptr) const {
        uint64 rel_addr = (uint64)subptr(ptr, memory);
        CUW4_ASSERT(is_aligned(rel_addr, conf_min_alignment), "pointer is not aligned");
        return records[rel_addr / conf_min_alignment];
    }

    inline void AllocShadowView::record_alloc(const void* ptr, uint64 size) {
        std::atomic_ref record{record_(ptr)};
        AllocRecord previous = record.load(std::memory_order_relaxed);
        if (previous.state == AllocState::InUse) [[unlikely]] {
            abort_invalid_alloc_(ptr, size, previous);
        }
        record.store({(uint32)size, AllocState::InUse}, std::memory_order_relaxed);
    }

    inline AllocRecord AllocShadowView::exchange_free_(const void* ptr, uint64 size) {
        return std::atomic_ref{record_(ptr)}.exchange({(uint32)size, AllocState::Freed}, std::memory_order_relaxed);
    }

    inline void AllocShadowView::record_free(const void* ptr, uint64 size) {
        AllocRecord previous = exchange_free_(ptr, size);
        if (previous != AllocRecord{(uint32)size, AllocState::InUse}) [[unlikely]] {
            abort_invalid_free_(ptr, size, previous);
        }
    }
}
