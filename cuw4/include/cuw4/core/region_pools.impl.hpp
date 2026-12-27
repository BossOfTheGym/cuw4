#pragma once

#include <atomic>
#include <new>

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
            pools->pools[region].fresh = specs.first_handle(region);
        }
    }

    inline uint32 RegionPoolsView::take_committed(uint32 region) {
        return RegionPoolListView_{&pool(region).committed}.pop(SimpleBackoff{}, RegionPoolOps_{links});
    }

    inline uint32 RegionPoolsView::take_not_committed(uint32 region) {
        uint32 handle = RegionPoolListView_{&pool(region).decommitted}.pop(SimpleBackoff{}, RegionPoolOps_{links});
        return handle != null_handle ? handle : RegionPoolStackView_{&pool(region).fresh, 2 * specs->first_handle(region)}.bump();
    }

    inline void RegionPoolsView::put_committed(const ChunkLocation& location) {
        RegionPoolListView_{&pool(location.region).committed}.push(location.handle, SimpleBackoff{}, RegionPoolOps_{links});
    }

    inline void RegionPoolsView::put_decommitted(const ChunkLocation& location) {
        RegionPoolListView_{&pool(location.region).decommitted}.push(location.handle, SimpleBackoff{}, RegionPoolOps_{links});
    }
}
