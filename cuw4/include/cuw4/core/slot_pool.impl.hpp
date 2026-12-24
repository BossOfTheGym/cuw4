#pragma once

#include <atomic>
#include <new>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/backoff.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/core/slot_pool.hpp"
#include "cuw4/sys/vmem.hpp"

namespace cuw4 {
    inline void SlotLinkOps::set_next(uint32 index, uint32 next) {
        std::atomic_ref{links[index].next}.store(next, std::memory_order_relaxed);
    }

    inline uint32 SlotLinkOps::get_next(uint32 index) {
        return std::atomic_ref{links[index].next}.load(std::memory_order_relaxed);
    }

    inline SlotPoolView SlotPoolView::create(Memory memory, const SlotPoolConfig& config) {
        if (CUW4_FAILS(memory.fits<SlotPool>(), "invalid memory") ||
            CUW4_FAILS(config.slot_size && is_aligned(config.slot_size, vmem_page_size()), "invalid slot size") ||
            CUW4_FAILS(config.capacity && config.capacity < SlotPoolTraits::null_link, "invalid capacity") ||
            CUW4_FAILS(config.slots && is_aligned(config.slots, vmem_page_size()), "invalid memory of slots") ||
            CUW4_FAILS(config.links && is_aligned(config.links, alignof(SlotLink)), "invalid memory of links")
        ) {
            return {};
        }
        auto* pool = new (memory.ptr) SlotPool{};
        pool->config = config;
        return {pool};
    }

    inline void* SlotPoolView::allocate() {
        uint32 index = AtomicListView<SlotPoolTraits>{&pool->free_slots}.pop(SimpleBackoff{}, SlotLinkOps{links_()});
        if (index == SlotPoolTraits::null_link) {
            index = AtomicBumpStackView<SlotPoolTraits>{&pool->top, (uint32)pool->config.capacity}.bump();
        }
        if (index == SlotPoolTraits::null_link) {
            return nullptr;
        }

        void* slot = slot_ptr_(index);
        std::atomic_ref committed{links_()[index].committed};
        // relaxed: only owners write it, the previous one has published it through the list
        if (!committed.load(std::memory_order_relaxed)) {
            if (!vmem_commit(slot, pool->config.slot_size, pool->config.sharing)) {
                push_free_(index);
                return nullptr;
            }
            // release: whoever sees the flag may access the memory
            committed.store(1, std::memory_order_release);
        }
        return slot;
    }

    inline void SlotPoolView::deallocate(void* slot) {
        uint32 slot_index = index(slot);
        CUW4_CHECK(this->slot(slot_index), "slot has never been allocated");
        push_free_(slot_index);
    }

    inline uint32 SlotPoolView::index(const void* slot) const {
        // a pointer below the slots gives a huge offset
        uint64 offset = (uint64)subptr(slot, pool->config.slots);
        uint64 index = offset / pool->config.slot_size;
        CUW4_CHECK(index < pool->config.capacity && offset % pool->config.slot_size == 0, "pointer is not a slot of the pool");
        return (uint32)index;
    }

    inline void* SlotPoolView::slot(uint32 index) const {
        if (index >= pool->config.capacity || !std::atomic_ref{links_()[index].committed}.load(std::memory_order_acquire)) {
            return nullptr;
        }
        return slot_ptr_(index);
    }

    inline uint32 SlotPoolView::used_bound() const {
        return std::atomic_ref{pool->top}.load(std::memory_order_relaxed);
    }

    inline SlotLink* SlotPoolView::links_() const {
        return (SlotLink*)pool->config.links;
    }

    inline void* SlotPoolView::slot_ptr_(uint32 index) const {
        return advance_ptr(pool->config.slots, (ptrdiff)(index * pool->config.slot_size));
    }

    inline void SlotPoolView::push_free_(uint32 index) {
        AtomicListView<SlotPoolTraits>{&pool->free_slots}.push(index, SimpleBackoff{}, SlotLinkOps{links_()});
    }
}
