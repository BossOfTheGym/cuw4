#pragma once

// Statistics. Plain structs of uint64 fields, taken with copy_counters: every field is exact, relations between the fields are not
// guaranteed while the allocator is in use.
//
// Bytes of allocations are what they take: the size of the pool or, in arenas, the size rounded up to conf_min_alignment.

#include "cuw4/alloc/arena_category.hpp"
#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/region_chunk_allocator.hpp"

namespace cuw4 {
    struct AmountStats {
        uint64 count{};
        uint64 bytes{};
    };

    // What the thread has done since it got its tla.
    struct ThreadOperationStats {
        AmountStats allocated{};
        AmountStats freed{};          // own memory
        AmountStats freed_remotely{}; // memory of other tlas
        AmountStats reclaimed{};      // chunks and bytes in them freed by other threads
    };

    // What the tla owns, including everything it has inherited from its previous owners.
    struct ThreadMemoryStats {
        AmountStats chunks[num_arena_categories]{}; // chunks used as arenas and pools
        AmountStats cached_chunks[num_rcas]{};      // unused chunks kept by the tla
        uint64 postponed_arenas{};                  // taken by reclaim but not processed yet because of the limit
    };

    struct ThreadStats {
        ThreadOperationStats operations{};
        ThreadMemoryStats memory{};
    };

    // Slots of tlas by state. Slots that were given back are free, those that have never been used are not counted.
    struct TlaStats {
        uint64 free{};
        uint64 alive{};
        uint64 dying{};
        uint64 dead{}; // also those that are being cleaned
        uint64 corrupted{};
    };

    struct AllocatorStats {
        RcaStats rca{};
        RcaStats rca_huge{};
        AmountStats chunks[num_arena_categories]{}; // of all tlas
        AmountStats cached_chunks{};                // of all tlas
        TlaStats tlas{};
        uint64 abandoned_frees{}; // frees of memory that belongs to abandoned allocators
    };
}
