#pragma once

// Allocator: the state shared by all threads. It only puts the parts together, see tla_view.hpp and tla_registry.hpp for the operations.
//
// Everything lives in one area of memory. The allocator is at its beginning:
//
//     | allocator | metadata of rcas, links of tlas | tlas          | alloc shadows | regions of the main rca | of the huge one |
//     | committed                                   | committed when they are used                                              |
//
// Fork:
// * private heap: the child gets a copy that may be inconsistent. It creates a new allocator and passes the old one as
//   prev_abandoned. The abandoned allocator is used only to recognize its pointers, so its area must stay mapped.
// * shared heap: the child uses the same allocator, but not the tlas of the parent.

#include "cuw4/alloc/options.hpp"
#include "cuw4/alloc/stats.hpp"
#include "cuw4/alloc/thread_local_allocator.hpp"
#include "cuw4/core/graveyard.hpp"
#include "cuw4/core/region_chunk_allocator.hpp"
#include "cuw4/core/slot_pool.hpp"
#include "cuw4/sys/vmem.hpp"

namespace cuw4 {
    struct AreaPart {
        uint64 offset{};
        uint64 size{};
    };

    struct RcaAreaParts {
        AreaPart handles{};
        AreaPart links{};
        AreaPart owners{};
        AreaPart shadow{};
        AreaPart regions{};
    };

    // This is the only place where the layout of the area is defined.
    struct AllocatorLayout {
        AreaPart allocator{};
        RcaAreaParts rcas[num_rcas]{}; // empty parts if the rca is disabled
        AreaPart tla_links{};
        AreaPart tlas{};

        uint64 committed_size{}; // beginning of the area
        uint64 size{};
        uint64 alignment{};
    };

    // options must be valid
    AllocatorLayout allocator_layout(const AllocatorOptions& options);

    // Derived from the options, checked on every allocation.
    struct AllocatorLimits {
        // A request that is not allowed never succeeds, an allowed one fails only if there is no memory.
        bool allow(ArenaCategory category, uint64 size, uint64 alignment) const;
        // The size of pools the request goes to, empty if it does not go to pools. The request must be allowed and its size must not be zero.
        PoolSize pool_size(ArenaCategory category, uint64 size, uint64 alignment) const;
        // Same if the category is known to use pools, any request: empty if the size or the alignment is zero. It does not tell if the alignment
        // is allowed.
        PoolSize pool_size(uint64 size, uint64 alignment) const;
        // Is there such a size, `full` is the full_size of a request. This is what the hot paths ask.
        bool fits_pools(uint64 full) const {
            return full - 1 < max_pool_size;
        }
        // Does a request of the category go to segments, to pools or to small arenas, whichever the category uses.
        bool fits_segments(ArenaCategory category, uint64 full) const {
            if (uses_pools(category)) {
                return fits_pools(full);
            }
            return uses_segment_arenas(category) && full - 1 < max_segment_arena_size;
        }
        // Same as allow for a batch, falsy if it is not allowed. A batch is allocated from one chunk. Size zero is treated as 1.
        BatchLayout batch_layout(ArenaCategory category, uint64 count, uint64 size, uint64 alignment) const;

        uint64 size_cutoff{};
        uint64 max_alignment{};
        uint64 max_alloc_size[num_arena_categories]{}; // zero if the rca is disabled
        uint64 max_pool_size{};          // zero if pools are turned off
        uint64 max_segment_arena_size{}; // zero if arenas in segments are turned off
        PoolConfig pool{};
        SegmentArenaConfig segment_arena{};
    };

    struct Allocator {
        // immutable
        AllocatorOptions options{};
        AllocatorLayout layout{};
        VMemRange area{};
        Allocator* prev_abandoned{};
        alignas(conf_cacheline) AllocatorLimits limits{};

        RegionChunkAllocator rcas[num_rcas]{}; // indexed by RcaKind, a disabled rca is empty
        SlotPool tlas{};
        Graveyard graveyard{};
        alignas(conf_cacheline) uint32 graveyard_hint{}; // atomic, incremented by every cleanup
        uint32 orphan_hint{};                            // atomic, incremented with every inspected slot
        uint64 num_lives{};                              // atomic, incremented when a thread gets a tla
        uint64 abandoned_frees{};                        // atomic
    };

    struct AllocatorView {
        // Options are validated, invalid sections are replaced by their defaults with a warning.
        // Falsy view if there is not enough memory or address space.
        static AllocatorView create(const AllocatorOptions& options, Allocator* prev_abandoned = nullptr);

        // Releases the area with everything allocated from it. No thread may own a tla: a held lock must stay mapped.
        void destroy();

        // Falsy view if the rca is disabled.
        RegionChunkAllocatorView rca(RcaKind kind) const;
        // Falsy view if the pointer does not belong to the allocator.
        RegionChunkAllocatorView find_rca(const void* ptr) const;
        // Gives chunks that are cached by the rcas back to the system. Chunks cached by tlas are not affected.
        void trim();
        // Does the pointer belong to one of the abandoned allocators.
        bool abandoned(const void* ptr) const;

        SlotPoolView tlas() const {
            return {&allocator->tlas};
        }

        GraveyardView graveyard() const {
            return {&allocator->graveyard};
        }

        const AllocatorLimits& limits() const {
            return allocator->limits;
        }

        // Looks through all tlas.
        AllocatorStats stats() const;

        explicit operator bool() const {
            return allocator;
        }

        bool create_rca_(RcaKind kind, const RcaConfig& config);
        Memory part_(const AreaPart& part) const;

        Allocator* allocator{};
    };
}

#include "cuw4/alloc/allocator.impl.hpp"
