#pragma once

#include <atomic>

#include "cuw4/base/assert.hpp"
#include "cuw4/core/chunk_shadow.hpp"

namespace cuw4 {
    inline ChunkShadowView ChunkShadowView::create(Memory memory) {
        if (CUW4_FAILS(memory.fits<const void*>(), "invalid memory")) {
            return {};
        }
        return {(const void**)memory.ptr, memory.size / sizeof(void*)};
    }

    inline void ChunkShadowView::set_owner(uint32 handle, const void* owner) {
        CUW4_CHECK(handle < num_handles, "invalid handle");
        CUW4_CHECK(owner, "chunk must have an owner");
        const void* expected = nullptr;
        bool set = std::atomic_ref{owners[handle]}.compare_exchange_strong(expected, owner, std::memory_order_relaxed);
        CUW4_CHECK(set, "chunk already has an owner");
    }

    inline void ChunkShadowView::reset_owner(uint32 handle, const void* owner) {
        CUW4_CHECK(handle < num_handles, "invalid handle");
        CUW4_CHECK(owner, "chunk must have an owner");
        const void* expected = owner;
        bool reset = std::atomic_ref{owners[handle]}.compare_exchange_strong(expected, nullptr, std::memory_order_relaxed);
        CUW4_CHECK(reset, "chunk belongs to another owner");
    }

    inline const void* ChunkShadowView::owner(uint32 handle) const {
        CUW4_CHECK(handle < num_handles, "invalid handle");
        return std::atomic_ref{owners[handle]}.load(std::memory_order_relaxed);
    }
}
