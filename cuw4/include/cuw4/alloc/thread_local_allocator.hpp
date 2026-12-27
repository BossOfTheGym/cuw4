#pragma once

// Thread local allocator (tla): everything one thread needs to allocate memory. Lives in a slot of the pool, its address never
// changes while it owns at least one chunk: chunk headers point to it.
//
// This file contains only the data and the rules of ownership. Operations with memory are in tla_view.hpp, the way tlas get from one
// thread to another is in tla_registry.hpp.
//
// Ownership:
// * The owner is the thread that holds the lock. A thread that uses a tla holds the lock until its death, others may only try
//   to take it. If they succeed the tla has no owner.
// * The owner may access everything. Others may only retire memory to `retired`, read the state, the owner and statistics, try the
//   lock and work with `linked`.
// * The state is changed only by the owner. A state read without the lock is a hint.
//
//     Free        the slot is in the pool or is being initialized. A zeroed slot is free
//     Alive       used by a thread
//     Dying       the thread is about to die but may still use the tla
//     Dead        nobody uses it, something in it is still in use
//     Cleaning    the owner is dead, somebody has taken it to clean or to use it
//     Corrupted   the owner died in the middle of an operation, nobody touches it anymore. Its memory is lost
//
// Operations: whoever modifies the tla does it within TlaOperationScope, which raises `busy`. If the owner dies meanwhile, the next one
// knows that the content cannot be trusted. The scope also tells tsan that the content may be left to others.

#include "cuw4/alloc/arena_category.hpp"
#include "cuw4/alloc/options.hpp"
#include "cuw4/alloc/stats.hpp"
#include "cuw4/arena/arena_allocator.hpp"
#include "cuw4/arena/arena_list.hpp"
#include "cuw4/arena/pool_allocator.hpp"
#include "cuw4/arena/segment_arena_allocator.hpp"
#include "cuw4/arena/step_split_bins.hpp"
#include "cuw4/core/graveyard.hpp"
#include "cuw4/core/retire_reclaim.hpp"
#include "cuw4/sys/robust_lock.hpp"

namespace cuw4 {
    enum class TlaState : uint32 { Free, Alive, Dying, Dead, Cleaning, Corrupted };

    // Arenas and pools of one category.
    struct ArenaSet {
        ArenaList small{};
        StepSplitBins large{};
        PoolAllocator pools{};            // empty if the category does not use them
        SegmentArenaAllocator segments{}; // one of these two is always empty, see conf_segment_arenas
    };

    // Handle of a chunk that is kept by the tla but not in use, replaces the one of its last user. The header is empty, so a free into the
    // chunk is detected.
    struct UnusedChunk {
        ChunkHeader header{};
        void* memory{};
        ListEntry list_entry{};
    };

    static_assert(sizeof(UnusedChunk) <= conf_handle_size);

    struct alignas(conf_owner_alignment) ThreadLocalAllocator {
        // Survives reuse of the slot: others may access it at any time.
        RobustLock lock{};
        uint32 id{};      // immutable, index of the slot
        uint32 created{}; // atomic, the slot is initialized
        uint32 owner{};   // atomic, id of the thread that uses the tla or was the last one to use it
        TlaState state{}; // atomic
        uint32 busy{};    // atomic, an operation is in progress
        uint32 linked{};  // atomic, see tla_registry.hpp
        GraveyardEntry grave{};

        // Written by the threads that free memory of this tla.
        alignas(conf_cacheline) RetireReclaimPtr retired{}; // atomic, list of chunks, the flag is always raised

        // Private to the owner.
        alignas(conf_cacheline) ThreadStats stats{}; // atomic, may be read by anyone
        uint64 ops_until_maintenance{};                        // the lesser of the next two, only this one changes with every operation
        uint64 ops_until_reclaim{};
        uint64 ops_until_cleanup{};
        RetiredChunks postponed{};                             // taken from `retired` but not processed yet
        ListEntry cached_chunks[num_rcas][conf_max_regions]{}; // lists of UnusedChunk
        ArenaSet arenas[num_arena_categories]{};
    };

    struct ThreadLocalAllocatorConfig {
        uint32 id{};
        HeapSharing sharing{};
        uint64 max_chunk_size_log2[num_arena_categories]{};
    };

    struct ThreadLocalAllocatorView {
        // The memory must be zeroed. It is not touched as a whole: others may already look at the state, which stays Free.
        // Falsy view if the config is invalid or if the system cannot create a lock.
        static ThreadLocalAllocatorView create(Memory memory, const ThreadLocalAllocatorConfig& config);

        TlaState state() const;
        // Publishes everything written to the tla before.
        void set_state(TlaState state);

        bool busy() const;
        void set_busy(bool busy);

        RobustLockView lock() const {
            return {&tla->lock};
        }

        RetireReclaimView retired() const {
            return {&tla->retired};
        }

        // does not own any chunk
        bool empty() const;

        explicit operator bool() const {
            return tla;
        }

        ThreadLocalAllocator* tla{};
    };

    // Must surround every operation with the tla, scopes are not nested. nullptr is allowed, there is nothing to protect then.
    struct TlaOperationScope {
        explicit TlaOperationScope(ThreadLocalAllocator* tla);
        ~TlaOperationScope();

        TlaOperationScope(const TlaOperationScope&) = delete;
        TlaOperationScope& operator=(const TlaOperationScope&) = delete;

        ThreadLocalAllocator* tla;
    };
}

#include "cuw4/alloc/thread_local_allocator.impl.hpp"
