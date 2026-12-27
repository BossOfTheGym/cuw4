#pragma once

#include <new>

#include "cuw4/atomic/counter.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/region_chunk_allocator.hpp"
#include "cuw4/sys/huge_pages.hpp"

namespace cuw4 {
    inline RcaLayout rca_layout(const RcaConfig& config, const RcaDiagnostics& diagnostics) {
        RegionSpecs specs = RegionSpecs::create(config, diagnostics);
        if (!specs) {
            return {};
        }
        return {
            .regions_size = specs.regions_size(),
            // enough for huge pages too: a page is not greater than a chunk
            .regions_alignment = intpow2(config.max_chunk_size_log2),
            .handles_size = specs.num_handles() * conf_handle_size,
            .links_size = specs.num_handles() * sizeof(uint32),
            .shadow_size = specs.shadows_size,
            .owners_size = diagnostics.chunk_shadow ? specs.num_handles() * sizeof(void*) : 0,
        };
    }

    inline RegionChunkAllocatorView RegionChunkAllocatorView::create(Memory memory, const RegionChunkAllocatorConfig& config) {
        RcaLayout layout = rca_layout(config.rca, config.diagnostics);
        if (!layout.regions_size
            || CUW4_FAILS(memory.fits<RegionChunkAllocator>(), "invalid memory")
            || CUW4_FAILS(config.regions.fits(layout.regions_size, layout.regions_alignment), "invalid memory of regions")
            || CUW4_FAILS(config.handles.fits(layout.handles_size, conf_cacheline), "invalid memory of handles")
            || CUW4_FAILS(config.links.fits(layout.links_size, alignof(uint32)), "invalid memory of links")
            || CUW4_FAILS(
                !layout.shadow_size || config.shadow.fits(layout.shadow_size, vmem_page_size()), "invalid memory of allocation shadows"
            )
            || CUW4_FAILS(
                !layout.owners_size || config.owners.fits(layout.owners_size, alignof(void*)), "invalid memory of chunk owners"
            )) {
            return {};
        }

        auto* rca = new (memory.ptr) RegionChunkAllocator{};
        rca->specs = RegionSpecs::create(config.rca, config.diagnostics);
        rca->regions = config.regions.ptr;
        rca->handles = config.handles.ptr;
        rca->links = (uint32*)config.links.ptr;
        rca->shadow = layout.shadow_size ? config.shadow.ptr : nullptr;
        if (layout.owners_size) {
            rca->chunk_shadow = ChunkShadowView::create({config.owners.ptr, layout.owners_size});
        }
        rca->sharing = config.sharing;
        rca->pages = setup_pages_(rca->regions, layout.regions_size, config.rca.page_size_log2, config.sharing);
        rca->keep_committed = config.rca.retain || rca->pages == VMemPages::HugeTlb;
        if (rca->keep_committed) {
            // Lists of splits are as cheap as slots then, and threads do not meet in them.
            rca->specs.region_cache_size_log2 = 0;
        }
        RegionPoolsView::create(&rca->pools, rca->specs);
        return {rca};
    }

    inline VMemPages RegionChunkAllocatorView::setup_pages_(
        void* regions, uint64 size, uint64 page_size_log2, HeapSharing sharing
    ) {
        if (page_size_log2 == 12) {
            return VMemPages::Regular;
        }
        if (page_size_log2 == 21) {
            return vmem_advise_huge(regions, size) ? VMemPages::TransparentHuge : VMemPages::Regular;
        }
        bool mapped = sharing == HeapSharing::Shared && system_huge_page_sizes().contains(page_size_log2)
            && vmem_map_hugetlb(regions, size, page_size_log2);
        return mapped ? VMemPages::HugeTlb : VMemPages::Regular;
    }

    inline Chunk RegionChunkAllocatorView::allocate(uint32 region, uint32 hint) {
        if (region >= num_regions()) {
            return {};
        }
        RegionPoolsView pools = pools_();
        uint32 handle = pools.take_from_slot(region, hint);
        // the counters have not changed when the chunk was put into the slot
        const bool counted = handle != pools.null_handle;
        if (!counted && rca->keep_committed) {
            handle = pools.take_committed(region, hint);
        }
        bool committed = handle != pools.null_handle;
        if (!committed) {
            handle = pools.take_not_committed(region, hint);
        }
        if (handle == pools.null_handle) {
            return {};
        }

        Chunk chunk = chunk_(rca->specs.locate_handle(handle));
        RegionPoolCounters& counters = pools.pool(chunk.location).counters;
        if (!committed) {
            if (!commit_(chunk)) {
                pools.put_decommitted(chunk.location);
                return {};
            }
            shared_counter_add(counters.committed, 1);
        }
        if (!counted) {
            shared_counter_add(counters.used, 1);
        }
        if (rca->sharing == HeapSharing::Private) {
            unpoison_memory(chunk.handle.ptr, chunk.handle.size);
        }
        return chunk;
    }

    inline void RegionChunkAllocatorView::deallocate(const Chunk& chunk, uint32 hint) {
        CUW4_CHECK(owns(chunk.memory), "chunk does not belong to the rca");
        // the location is not trusted: a mistake here would spread to the chunks of others
        Chunk located = locate(chunk.memory);
        CUW4_CHECK(chunk.memory == located.memory && chunk.location.handle == located.location.handle, "invalid chunk");

        if (rca->sharing == HeapSharing::Private) {
            poison_memory(located.handle.ptr, located.handle.size);
        }
        if (!pools_().try_put_to_slot(located.location, hint)) {
            release_(located);
        }
    }

    inline void RegionChunkAllocatorView::trim() {
        RegionPoolsView pools = pools_();
        for (uint32 region = 0; region < num_regions(); region++) {
            // not until the slots are empty: other threads may fill them all the time
            for (uint32 slot = 0; slot < rca->specs.num_slots(region); slot++) {
                uint32 handle = pools.take_from_slot(region, slot);
                if (handle != pools.null_handle) {
                    release_(chunk_(rca->specs.locate_handle(handle)));
                }
            }
        }
    }

    inline void RegionChunkAllocatorView::release_(const Chunk& chunk) {
        RegionPoolsView pools = pools_();
        RegionPoolCounters& counters = pools.pool(chunk.location).counters;
        shared_counter_sub(counters.used, 1);
        if (rca->keep_committed) {
            pools.put_committed(chunk.location);
        } else {
            decommit_(chunk);
            shared_counter_sub(counters.committed, 1);
            pools.put_decommitted(chunk.location);
        }
    }

    inline Chunk RegionChunkAllocatorView::locate(const void* ptr) const {
        CUW4_ASSERT(owns(ptr), "pointer does not belong to the rca");
        return chunk_(rca->specs.locate((uint64)subptr(ptr, rca->regions)));
    }

    inline void* RegionChunkAllocatorView::locate_handle(const void* ptr) const {
        CUW4_ASSERT(owns(ptr), "pointer does not belong to the rca");
        void* handle = handle_(rca->specs.find_handle((uint64)subptr(ptr, rca->regions)));
        if (!handle) {
            // removes the check from a caller that has nullptr for foreign pointers
            __builtin_unreachable();
        }
        return handle;
    }

    inline void* RegionChunkAllocatorView::handle_(uint64 handle) const {
        return advance_ptr(rca->handles, (ptrdiff)(handle * conf_handle_size));
    }

    inline bool RegionChunkAllocatorView::owns(const void* ptr) const {
        // Pointers below the regions wrap around. The region is compared and not the offset: locate needs it too.
        return divpow2((uintptr)ptr - (uintptr)rca->regions, rca->specs.region_size_log2) < rca->specs.num_regions;
    }

    inline RcaStats RegionChunkAllocatorView::stats() const {
        const RegionSpecs& specs = rca->specs;
        RcaStats stats{.num_regions = specs.num_regions};
        for (uint32 region = 0; region < specs.num_regions; region++) {
            RcaRegionStats& region_stats = stats.regions[region];
            region_stats.total = intpow2(specs.num_chunks_log2(region));
            for (uint32 split = 0; split < specs.num_splits(); split++) {
                RegionPoolCounters counters = copy_counters(rca->pools.pools[region][split].counters);
                region_stats.used += counters.used;
                region_stats.committed += counters.committed;
            }
            // Counters of the pools do not know about slots, so that a chunk passes through a slot with one atomic operation. The
            // slots and the counters are read at different moments, the difference may be less than zero.
            uint64 cached = pools_().count_in_slots(region);
            region_stats.used -= cached < region_stats.used ? cached : region_stats.used;
        }
        return stats;
    }

    inline Chunk RegionChunkAllocatorView::chunk_(const ChunkLocation& location) const {
        const RegionSpecs& specs = rca->specs;
        Chunk chunk{
            .memory = advance_ptr(rca->regions, (ptrdiff)specs.chunk_offset(location)),
            .size = intpow2(specs.chunk_size_log2(location.region)),
            .handle = {handle_(location.handle), conf_handle_size},
            .location = location,
        };
        if (rca->shadow) {
            uint64 shadow_size = intpow2(specs.shadow_size_log2(location.region));
            chunk.shadow = {advance_ptr(rca->shadow, (ptrdiff)specs.shadow_offset(location)), shadow_size};
        }
        return chunk;
    }

    // There is nothing to roll back on failure: committed memory that has not been touched takes no place, huge pages cannot be
    // given back.
    inline bool RegionChunkAllocatorView::commit_(const Chunk& chunk) {
        if (chunk.shadow && !vmem_commit(chunk.shadow.ptr, chunk.shadow.size, rca->sharing)) {
            return false;
        }
        return rca->pages == VMemPages::HugeTlb
            ? vmem_populate(chunk.memory, chunk.size)
            : vmem_commit(chunk.memory, chunk.size, rca->sharing);
    }

    // A failure is not a problem: the memory is not returned to the system now, but it can be committed again.
    inline void RegionChunkAllocatorView::decommit_(const Chunk& chunk) {
        vmem_decommit(chunk.memory, chunk.size, rca->sharing);
        if (chunk.shadow) {
            vmem_decommit(chunk.shadow.ptr, chunk.shadow.size, rca->sharing);
        }
    }
}
