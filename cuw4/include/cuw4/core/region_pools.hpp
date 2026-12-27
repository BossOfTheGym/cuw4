#pragma once

// Free chunks of an rca. Chunks are identified by indices of their handles, memory of the chunks is never accessed.
//
// Every region has its own pool, all threads share it. They come here rarely: a tla keeps the chunks it has released.
//
// A free chunk is in one of three places:
// * committed    list of released chunks that are still committed
// * decommitted  list of released chunks that are not committed
// * fresh        chunks that have never been used, not committed
// Committed chunks are kept separately because they must be found first: they cost nothing, and there may be no memory to commit
// another one.
//
// Threads: everything may be called by any thread. A chunk that was taken belongs to the caller until it is put back. What was
// written before put is visible after take.
//
// The three places are visited one by one. If other threads put and take chunks at the same time nothing may be found even though
// there was a free chunk in some other place at any moment. This is possible only when the region is almost exhausted.
//
// A thread killed in the middle of an operation leaves the pools valid. The chunk it was taking or putting is lost.

#include <cstddef>

#include "cuw4/atomic/atomic_bump_stack.hpp"
#include "cuw4/atomic/atomic_list.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/conf.hpp"
#include "cuw4/core/region_specs.hpp"

namespace cuw4 {
    struct RegionPoolTraits {
        using LinkType = uint32;

        static constexpr LinkType null_link = 0xFFFFFFFF;
    };

    // Counters of a pool live next to its lists: whoever takes or puts a chunk modifies the cacheline anyway.
    struct RegionPoolCounters {
        uint64 used{};
        uint64 committed{};
    };

    // Written by all threads, so it is apart from other pools and from everything that is only read.
    struct alignas(conf_cacheline_pair) RegionPool {
        AtomicListHead<RegionPoolTraits> committed{};   // atomic
        AtomicListHead<RegionPoolTraits> decommitted{}; // atomic
        uint32 fresh{};                                 // atomic, the first fresh chunk
        RegionPoolCounters counters{};                  // atomic, maintained by the rca
    };

    static_assert(offsetof(RegionPool, counters) + sizeof(RegionPoolCounters) <= conf_cacheline);

    // pools that do not exist in the current config are empty
    struct RegionPools {
        RegionPool pools[conf_max_regions]{};
    };

    struct RegionPoolsView {
        static constexpr uint32 null_handle = RegionPoolTraits::null_link;

        // All chunks are fresh.
        static void create(RegionPools* pools, const RegionSpecs& specs);

        // null_handle if nothing was found
        [[nodiscard]] uint32 take_committed(uint32 region);
        [[nodiscard]] uint32 take_not_committed(uint32 region);

        void put_committed(const ChunkLocation& location);
        void put_decommitted(const ChunkLocation& location);

        RegionPool& pool(uint32 region) {
            CUW4_ASSERT(region < specs->num_regions, "invalid region");
            return pools->pools[region];
        }

        RegionPools* pools{};
        const RegionSpecs* specs{};
        uint32* links{}; // atomic, a link per chunk, content of a fresh chunk's link does not matter
    };
}

#include "cuw4/core/region_pools.impl.hpp"
