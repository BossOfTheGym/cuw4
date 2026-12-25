#pragma once

#include <atomic>

#include "cuw4/alloc/thread_local_allocator.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/sanitizers.hpp"

namespace cuw4 {
    inline ThreadLocalAllocatorView ThreadLocalAllocatorView::create(Memory memory, const ThreadLocalAllocatorConfig& config) {
        if (CUW4_FAILS(memory.fits<ThreadLocalAllocator>(), "invalid memory") ||
            CUW4_FAILS(config.num_alignments && config.num_alignments <= conf_max_alignments, "invalid number of alignments")
        ) {
            return {};
        }
        // zeroed memory is a valid tla except for the fields below
        auto* tla = (ThreadLocalAllocator*)memory.ptr;
        if (!RobustLockView::create(Memory::from(&tla->lock), config.sharing)) {
            return {};
        }
        for (uint32 i = 0; i < num_arena_categories; i++) {
            ArenaSet& set = tla->arenas[i];
            const StepSplitBinsConfig large_config{.max_arena_size_log2 = config.max_chunk_size_log2[i]};
            for (uint64 k = 0; k < config.num_alignments; k++) {
                if (!ArenaListView::create(Memory::from(&set.small[k]))
                    || !StepSplitBinsView::create(Memory::from(&set.large[k]), large_config)) {
                    return {};
                }
            }
        }
        for (auto& regions : tla->cached_arenas) {
            for (ListEntry& arenas : regions) {
                list_init(&arenas);
            }
        }
        tla->id = config.id;
        tla->retired = RetireReclaimPtr::from_ptr(nullptr, true);
        return {tla};
    }

    inline TlaState ThreadLocalAllocatorView::state() const {
        return std::atomic_ref{tla->state}.load(std::memory_order_acquire);
    }

    inline void ThreadLocalAllocatorView::set_state(TlaState state) {
        std::atomic_ref{tla->state}.store(state, std::memory_order_release);
    }

    inline bool ThreadLocalAllocatorView::busy() const {
        return std::atomic_ref{tla->busy}.load(std::memory_order_relaxed);
    }

    // The flag is read by another thread only after the death of the owner. A dead thread has executed all instructions before some
    // point and none after it, and the system publishes the result. So it is enough to keep the compiler from moving
    // modifications of the tla out of the operation.
    inline void ThreadLocalAllocatorView::set_busy(bool busy) {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        std::atomic_ref{tla->busy}.store(busy, std::memory_order_relaxed);
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }

    inline bool ThreadLocalAllocatorView::empty() const {
        const ThreadMemoryStats& memory = tla->stats.memory;
        uint64 num_chunks = 0;
        for (const AmountStats& cached : memory.cached_chunks) {
            num_chunks += cached.count;
        }
        for (const AmountStats& chunks : memory.chunks) {
            num_chunks += chunks.count;
        }
        return num_chunks == 0;
    }

    inline TlaOperationScope::TlaOperationScope(ThreadLocalAllocator* tla) : tla{tla} {
        if (tla) {
            ThreadLocalAllocatorView view{tla};
            CUW4_ASSERT(!view.busy(), "operation inside of another operation");
            view.set_busy(true);
        }
    }

    inline TlaOperationScope::~TlaOperationScope() {
        if (tla) {
            ThreadLocalAllocatorView{tla}.set_busy(false);
            tsan_release(&tla->lock);
        }
    }
}
