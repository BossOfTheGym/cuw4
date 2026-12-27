#pragma once

#include <algorithm>
#include <new>

#include "cuw4/alloc/allocator.hpp"
#include "cuw4/atomic/counter.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/ptr.hpp"

namespace cuw4 {
    inline AreaPart add_part_(AllocatorLayout& layout, uint64 size, uint64 alignment) {
        if (!size) {
            return {};
        }
        AreaPart part{align(layout.size, alignment), size};
        layout.size = part.offset + part.size;
        layout.alignment = layout.alignment > alignment ? layout.alignment : alignment;
        return part;
    }

    inline uint64 tla_slot_size_() {
        return align(sizeof(ThreadLocalAllocator), vmem_page_size());
    }

    // the config of an rca, nullptr if it is disabled
    inline const RcaConfig* rca_config_(const AllocatorOptions& options, RcaKind kind) {
        if (kind == RcaKind::Main) {
            return &options.rca;
        }
        return options.rca_huge.enabled ? &options.rca_huge.config : nullptr;
    }

    inline AllocatorLayout allocator_layout(const AllocatorOptions& options) {
        const uint64 page_size = vmem_page_size();

        RcaLayout rca_layouts[num_rcas];
        for (uint32 i = 0; i < num_rcas; i++) {
            const RcaConfig* config = rca_config_(options, (RcaKind)i);
            rca_layouts[i] = config ? rca_layout(*config, options.diagnostics) : RcaLayout{};
        }

        AllocatorLayout layout;
        layout.allocator = add_part_(layout, sizeof(Allocator), alignof(Allocator));
        for (uint32 i = 0; i < num_rcas; i++) {
            RcaAreaParts& parts = layout.rcas[i];
            parts.handles = add_part_(layout, rca_layouts[i].handles_size, conf_cacheline);
            parts.links = add_part_(layout, rca_layouts[i].links_size, conf_cacheline);
            parts.owners = add_part_(layout, rca_layouts[i].owners_size, conf_cacheline);
        }
        layout.tla_links = add_part_(layout, slot_pool_links_size(options.allocator.max_threads), conf_cacheline);
        layout.committed_size = align(layout.size, page_size);

        layout.tlas = add_part_(layout, options.allocator.max_threads * tla_slot_size_(), page_size);
        for (uint32 i = 0; i < num_rcas; i++) {
            layout.rcas[i].shadow = add_part_(layout, rca_layouts[i].shadow_size, page_size);
        }
        for (uint32 i = 0; i < num_rcas; i++) {
            layout.rcas[i].regions = add_part_(layout, rca_layouts[i].regions_size, rca_layouts[i].regions_alignment);
        }
        return layout;
    }

    inline bool AllocatorLimits::allow(ArenaCategory category, uint64 size, uint64 alignment) const {
        return size <= max_alloc_size[(uint32)category] && alignment <= max_alignment && is_alignment(alignment);
    }

    inline PoolSize AllocatorLimits::pool_size(ArenaCategory category, uint64 size, uint64 alignment) const {
        return uses_pools(category) ? pool_size(size, alignment) : PoolSize{};
    }

    inline PoolSize AllocatorLimits::pool_size(uint64 size, uint64 alignment) const {
        const uint64 full = full_size(size, alignment);
        return fits_pools(full) ? PoolSize::at_least(full) : PoolSize{};
    }

    inline BatchLayout AllocatorLimits::batch_layout(ArenaCategory category, uint64 count, uint64 size, uint64 alignment) const {
        size = size ? size : 1;
        if (!count || count > max_alloc_size[(uint32)category] || !allow(category, size, alignment)) {
            return {};
        }
        // neither the count nor the stride exceeds the double size of the greatest chunk, their product does not overflow
        static_assert(2 * (conf_max_chunk_size_log2 + 1) < bitsize<uint64>());
        BatchLayout batch{count, size, align(size, std::max(alignment, conf_min_alignment))};
        return allow(category, batch.total_size(), alignment) ? batch : BatchLayout{};
    }

    inline AllocatorView AllocatorView::create(const AllocatorOptions& options, Allocator* prev_abandoned) {
        AllocatorOptions valid_options = options;
        validate_options(valid_options);
        const HeapSharing sharing = valid_options.allocator.heap_sharing;

        AllocatorLayout layout = allocator_layout(valid_options);
        VMemRange area = vmem_reserve(layout.size, layout.alignment, sharing);
        if (!area) {
            return {};
        }
        if (!vmem_commit(area.ptr, layout.committed_size, sharing)) {
            vmem_release(area);
            return {};
        }

        AllocatorView view{new (area.ptr) Allocator{}};
        Allocator* allocator = view.allocator;
        allocator->options = valid_options;
        allocator->layout = layout;
        allocator->area = area;
        allocator->prev_abandoned = prev_abandoned;

        SlotPoolConfig tlas_config{
            .slot_size = tla_slot_size_(),
            .capacity = valid_options.allocator.max_threads,
            .sharing = sharing,
            .slots = view.part_(layout.tlas).ptr,
            .links = view.part_(layout.tla_links).ptr,
        };
        bool created = view.create_rca_(RcaKind::Main, valid_options.rca)
            && (!valid_options.rca_huge.enabled || view.create_rca_(RcaKind::Huge, valid_options.rca_huge.config))
            && SlotPoolView::create(Memory::from(&allocator->tlas), tlas_config)
            && GraveyardView::create(Memory::from(&allocator->graveyard));
        if (!created) {
            vmem_release(area);
            return {};
        }

        allocator->limits.size_cutoff = intpow2(valid_options.allocator.size_cutoff_log2);
        allocator->limits.max_alignment = intpow2(valid_options.allocator.max_alignment_log2);
        allocator->limits.max_pool_size = valid_options.pool.max_size();
        allocator->limits.pool = valid_options.pool;
        allocator->limits.max_segment_arena_size = valid_options.segment_arena.max_size();
        allocator->limits.segment_arena = valid_options.segment_arena;
        for (uint32 i = 0; i < num_arena_categories; i++) {
            RegionChunkAllocatorView rca = view.rca(rca_kind((ArenaCategory)i));
            allocator->limits.max_alloc_size[i] = rca ? rca.max_chunk_size() : 0;
        }
        return view;
    }

    inline bool AllocatorView::create_rca_(RcaKind kind, const RcaConfig& config) {
        const RcaAreaParts& parts = allocator->layout.rcas[(uint32)kind];
        RegionChunkAllocatorConfig rca_config{
            .rca = config,
            .diagnostics = allocator->options.diagnostics,
            .sharing = allocator->options.allocator.heap_sharing,
            .regions = part_(parts.regions),
            .handles = part_(parts.handles),
            .links = part_(parts.links),
            .shadow = part_(parts.shadow),
            .owners = part_(parts.owners),
        };
        return (bool)RegionChunkAllocatorView::create(Memory::from(&allocator->rcas[(uint32)kind]), rca_config);
    }

    inline Memory AllocatorView::part_(const AreaPart& part) const {
        return part.size ? Memory{advance_ptr(allocator->area.ptr, (ptrdiff)part.offset), part.size} : Memory{};
    }

    inline void AllocatorView::destroy() {
        // the range is a part of the area
        VMemRange area = allocator->area;
        CUW4_CHECK(vmem_release(area), "cannot release the area of the allocator");
        allocator = nullptr;
    }

    inline RegionChunkAllocatorView AllocatorView::rca(RcaKind kind) const {
        RegionChunkAllocator* rca = &allocator->rcas[(uint32)kind];
        return {rca->specs ? rca : nullptr};
    }

    // an rca that is disabled owns nothing
    inline RegionChunkAllocatorView AllocatorView::find_rca(const void* ptr) const {
        for (RegionChunkAllocator& rca : allocator->rcas) {
            if (RegionChunkAllocatorView{&rca}.owns(ptr)) {
                return {&rca};
            }
        }
        return {};
    }

    inline void AllocatorView::trim() {
        for (uint32 kind = 0; kind < num_rcas; kind++) {
            if (RegionChunkAllocatorView view = rca((RcaKind)kind)) {
                view.trim();
            }
        }
    }

    inline bool AllocatorView::abandoned(const void* ptr) const {
        for (Allocator* prev = allocator->prev_abandoned; prev; prev = prev->prev_abandoned) {
            if (AllocatorView{prev}.find_rca(ptr)) {
                return true;
            }
        }
        return false;
    }

    inline void sum_amounts_(AmountStats& total, const AmountStats& amount) {
        total.count += amount.count;
        total.bytes += amount.bytes;
    }

    inline AllocatorStats AllocatorView::stats() const {
        AllocatorStats stats;
        stats.rca = rca(RcaKind::Main).stats();
        if (RegionChunkAllocatorView huge = rca(RcaKind::Huge)) {
            stats.rca_huge = huge.stats();
        }
        stats.abandoned_frees = copy_counters(allocator->abandoned_frees);

        for (uint32 i = 0; i < tlas().used_bound(); i++) {
            auto* tla = (ThreadLocalAllocator*)tlas().slot(i);
            // a free tla owns nothing, it may be not initialized
            TlaState state = tla ? ThreadLocalAllocatorView{tla}.state() : TlaState::Free;
            switch (state) {
                case TlaState::Free: stats.tlas.free++; continue;
                case TlaState::Alive: stats.tlas.alive++; break;
                case TlaState::Dying: stats.tlas.dying++; break;
                case TlaState::Dead:
                case TlaState::Cleaning: stats.tlas.dead++; break;
                case TlaState::Corrupted: stats.tlas.corrupted++; break;
            }
            ThreadMemoryStats memory = copy_counters(tla->stats.memory);
            for (uint32 category = 0; category < num_arena_categories; category++) {
                sum_amounts_(stats.chunks[category], memory.chunks[category]);
            }
            for (const AmountStats& cached : memory.cached_chunks) {
                sum_amounts_(stats.cached_chunks, cached);
            }
        }
        return stats;
    }
}
