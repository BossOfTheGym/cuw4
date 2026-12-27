#pragma once

#include <atomic>
#include <new>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/backoff.hpp"
#include "cuw4/core/region_pools.hpp"

namespace cuw4 {
    using RegionPoolListView_ = AtomicListView<RegionPoolTraits>;
    using RegionPoolStackView_ = AtomicBumpStackView<RegionPoolTraits>;

    struct RegionPoolOps_ {
        void set_next(uint32 handle, uint32 next) const {
            std::atomic_ref{links[handle]}.store(next, std::memory_order_relaxed);
        }

        uint32 get_next(uint32 handle) const {
            return std::atomic_ref{links[handle]}.load(std::memory_order_relaxed);
        }

        uint32* links{};
    };

    inline void RegionPoolsView::create(RegionPools* pools, const RegionSpecs& specs) {
        new (pools) RegionPools{};
        for (uint32 region = 0; region < specs.num_regions; region++) {
            for (uint32 split = 0; split < specs.num_splits(); split++) {
                RegionPool& pool = pools->pools[region][split];
                pool.fresh = specs.first_handle(region, split);
                pool.limit = specs.first_handle(region, split + 1);
            }
        }
    }

    // There is no ABA problem in slots. An exchange takes whatever is in the slot at this moment and uses nothing that was read before.
    // A put expects an empty slot, and all empty slots are the same, it does not matter what was there in between. An index is in at
    // most one slot, because only the holder of the chunk puts it.

    inline uint32 RegionPoolsView::take_from_slot(uint32 region, uint32 hint) {
        CUW4_ASSERT(region < specs->num_regions, "invalid region");
        uint32 num_slots = specs->num_slots(region);
        for (uint32 i = 0; i < num_slots; i++) {
            std::atomic_ref ref{pools->slots[region][(hint + i) & (num_slots - 1)].handle};
            // an empty slot is only read, its cacheline stays shared
            if (ref.load(std::memory_order_relaxed) == null_handle) {
                continue;
            }
            // acquire: what was written before the put is visible
            uint32 handle = ref.exchange(null_handle, std::memory_order_acquire);
            if (handle != null_handle) {
                return handle;
            }
        }
        return null_handle;
    }

    inline bool RegionPoolsView::try_put_to_slot(const ChunkLocation& location, uint32 hint) {
        uint32 num_slots = specs->num_slots(location.region);
        for (uint32 i = 0; i < num_slots; i++) {
            std::atomic_ref ref{pools->slots[location.region][(hint + i) & (num_slots - 1)].handle};
            uint32 expected = null_handle;
            // release: publishes the chunk and its handle
            if (ref.load(std::memory_order_relaxed) == null_handle
                && ref.compare_exchange_strong(
                    expected, location.handle, std::memory_order_release, std::memory_order_relaxed
                )) {
                return true;
            }
        }
        return false;
    }

    inline uint32 RegionPoolsView::count_in_slots(uint32 region) const {
        uint32 count = 0;
        for (uint32 i = 0; i < specs->num_slots(region); i++) {
            count += std::atomic_ref{pools->slots[region][i].handle}.load(std::memory_order_relaxed) != null_handle;
        }
        return count;
    }

    template<class Take>
    uint32 RegionPoolsView::search_(uint32 region, uint32 hint, Take&& take) {
        CUW4_ASSERT(region < specs->num_regions, "invalid region");
        uint32 num_splits = specs->num_splits();
        for (uint32 i = 0; i < num_splits; i++) {
            uint32 handle = take(pools->pools[region][(hint + i) & (num_splits - 1)]);
            if (handle != null_handle) {
                return handle;
            }
        }
        return null_handle;
    }

    inline uint32 RegionPoolsView::take_committed(uint32 region, uint32 hint) {
        return search_(region, hint, [this](RegionPool& pool) {
            return RegionPoolListView_{&pool.committed}.pop(SimpleBackoff{}, RegionPoolOps_{links});
        });
    }

    inline uint32 RegionPoolsView::take_not_committed(uint32 region, uint32 hint) {
        return search_(region, hint, [this](RegionPool& pool) {
            uint32 handle = RegionPoolListView_{&pool.decommitted}.pop(SimpleBackoff{}, RegionPoolOps_{links});
            return handle != null_handle ? handle : RegionPoolStackView_{&pool.fresh, pool.limit}.bump();
        });
    }

    inline void RegionPoolsView::put_committed(const ChunkLocation& location) {
        RegionPoolListView_{&pool(location).committed}.push(location.handle, SimpleBackoff{}, RegionPoolOps_{links});
    }

    inline void RegionPoolsView::put_decommitted(const ChunkLocation& location) {
        RegionPoolListView_{&pool(location).decommitted}.push(location.handle, SimpleBackoff{}, RegionPoolOps_{links});
    }
}
