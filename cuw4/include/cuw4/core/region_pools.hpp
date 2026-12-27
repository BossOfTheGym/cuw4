#pragma once

// Free chunks of an rca. Chunks are identified by indices of their handles, memory of the chunks is never accessed.
//
// Every split of every region has its own pool, so threads that start from different splits do not compete. A chunk always
// returns to the pool of its split.
//
// A free chunk is in one of four places:
// * slot         a released chunk that is still committed, taken and put with a single atomic operation
// * committed    list of released chunks that are still committed
// * decommitted  list of released chunks that are not committed
// * fresh        chunks that have never been used, not committed
// Committed chunks are kept separately because they must be found first: they cost nothing, and there may be no memory to commit
// another one.
//
// Slots belong to the whole region and not to a split. There are only a few of them, see RegionSpecs::num_slots: they exist to pass a
// chunk from a thread to a thread without giving its memory to the system and without touching the lists. A slot contains the index
// of a chunk or null_handle. A chunk that finds no empty slot goes to a list.
//
// Threads: everything may be called by any thread. A chunk that was taken belongs to the caller until it is put back. What was
// written before put is visible after take.
//
// A search goes through the pools one by one. If other threads put and take chunks at the same time it may find nothing even
// though there was a free chunk in some other pool at any moment. This is possible only when the region is almost exhausted.
//
// A thread killed in the middle of an operation leaves the pools valid. The chunk it was taking or putting is lost.

#include "cuw4/atomic/atomic_bump_stack.hpp"
#include "cuw4/atomic/atomic_list.hpp"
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

    struct alignas(conf_cacheline) RegionPool {
        AtomicListHead<RegionPoolTraits> committed{};   // atomic
        AtomicListHead<RegionPoolTraits> decommitted{}; // atomic
        uint32 fresh{};                                 // atomic, the first fresh chunk
        uint32 limit{};                                 // immutable, the end of the split
        RegionPoolCounters counters{};                  // atomic, maintained by the rca, chunks in slots count as used
    };

    static_assert(sizeof(RegionPool) == conf_cacheline);

    // in its own cacheline, threads start from different slots
    struct alignas(conf_cacheline) RegionSlot {
        uint32 handle{RegionPoolTraits::null_link}; // atomic
    };

    // pools and slots that do not exist in the current config are empty
    struct RegionPools {
        RegionSlot slots[conf_max_regions][intpow2(conf_max_region_slots_log2)]{};
        RegionPool pools[conf_max_regions][intpow2(conf_max_splits_log2)]{};
    };

    struct RegionPoolsView {
        static constexpr uint32 null_handle = RegionPoolTraits::null_link;

        // All chunks are fresh.
        static void create(RegionPools* pools, const RegionSpecs& specs);

        // Hint selects the slot where the search starts, any value is allowed.
        [[nodiscard]] uint32 take_from_slot(uint32 region, uint32 hint);
        // false if there is no empty slot, the chunk still belongs to the caller then
        [[nodiscard]] bool try_put_to_slot(const ChunkLocation& location, uint32 hint);
        // the number of chunks in the slots of the region
        uint32 count_in_slots(uint32 region) const;

        // Hint selects the split where the search starts, any value is allowed. null_handle if nothing was found.
        [[nodiscard]] uint32 take_committed(uint32 region, uint32 hint);
        [[nodiscard]] uint32 take_not_committed(uint32 region, uint32 hint);

        void put_committed(const ChunkLocation& location);
        void put_decommitted(const ChunkLocation& location);

        RegionPool& pool(const ChunkLocation& location) {
            return pools->pools[location.region][specs->split(location)];
        }

        // calls take(pool) for pools of the region until it returns a chunk
        template<class Take>
        uint32 search_(uint32 region, uint32 hint, Take&& take);

        RegionPools* pools{};
        const RegionSpecs* specs{};
        uint32* links{}; // atomic, a link per chunk, content of a fresh chunk's link does not matter
    };
}

#include "cuw4/core/region_pools.impl.hpp"
