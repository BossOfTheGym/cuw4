#pragma once

#include <algorithm>
#include <new>
#include <utility>

#include "cuw4/alloc/tla_view.hpp"
#include "cuw4/atomic/counter.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/backoff.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/conf.hpp"
#include "cuw4/base/raw_message.hpp"
#include "cuw4/core/segment_retire.hpp"

namespace cuw4 {
    inline void add_amount_(AmountStats& stats, uint64 bytes) {
        counter_add(stats.count, 1);
        counter_add(stats.bytes, bytes);
    }

    inline void sub_amount_(AmountStats& stats, uint64 bytes) {
        counter_sub(stats.count, 1);
        counter_sub(stats.bytes, bytes);
    }

    // always_inline: otherwise everything the function captures is passed through memory
    template<class Function>
    [[gnu::always_inline]] inline auto TlaMemoryView::with_arenas_(ArenaType type, Function&& function) {
        ArenaSet& set = tla->arenas[(uint32)type.category];
        switch (type.kind) {
            case ArenaKind::Small: return function(ArenaAllocatorView<ArenaListView>{{&set.small}});
            case ArenaKind::Large: return function(ArenaAllocatorView<StepSplitBinsView>{{&set.large}});
            case ArenaKind::Pool:
            case ArenaKind::Segment: break;
        }
        CUW4_ABORT("invalid kind of an arena");
    }

    inline void* TlaMemoryView::allocate(ArenaCategory category, uint64 size, uint64 alignment) {
        const AllocatorLimits& limits = allocator->limits;
        size = size ? size : 1;
        if (!limits.allow(category, size, alignment)) [[unlikely]] {
            return nullptr;
        }
        if (!limits.fits_segments(category, full_size(size, alignment))) {
            return allocate_from_arenas_(category, size, alignment);
        }
        if (uses_segment_arenas(category)) {
            SegmentArenaAllocatorView arenas = segments_(category);
            void* ptr = arenas.allocate(size, alignment);
            if (!ptr) {
                ptr = allocate_slow_(*this, arenas, {category, ArenaKind::Segment}, size, alignment);
            }
            if (ptr) {
                add_amount_(tla->stats.operations.allocated, align(size, conf_min_alignment));
            }
            return ptr;
        }
        const PoolSize pool_size = limits.pool_size(size, alignment);
        PoolAllocatorView pools = pools_(category);
        void* ptr = pools.allocate(size, pool_size);
        if (!ptr) {
            ptr = allocate_slow_(*this, pools, {category, ArenaKind::Pool}, size, pool_size);
        }
        if (ptr) {
            add_amount_(tla->stats.operations.allocated, pool_size.size());
        }
        return ptr;
    }

    [[gnu::always_inline]] inline void* TlaMemoryView::allocate_from_segments(
        ArenaCategory category, uint64 size, uint64 alignment, uint64 full
    ) {
        CUW4_ASSERT(allocator->limits.fits_segments(category, full), "request does not go to segments");
        if (uses_segment_arenas(category)) {
            void* ptr = segments_(category).allocate(size, alignment);
            if (ptr) [[likely]] {
                add_amount_(tla->stats.operations.allocated, align(size, conf_min_alignment));
            }
            return ptr;
        }
        const PoolSize pool_size = PoolSize::at_least(full);
        void* ptr = pools_(category).allocate(size, pool_size);
        if (ptr) [[likely]] {
            add_amount_(tla->stats.operations.allocated, pool_size.size());
        }
        return ptr;
    }

    inline void* TlaMemoryView::allocate_from_arenas_(ArenaCategory category, uint64 size, uint64 alignment) {
        const AllocatorLimits& limits = allocator->limits;
        bool small = size <= limits.size_cutoff && alignment <= limits.size_cutoff;
        ArenaType type{category, small ? ArenaKind::Small : ArenaKind::Large};
        void* ptr = with_arenas_(type, [&](auto arenas) {
            void* ptr = arenas.allocate(size, alignment);
            return ptr ? ptr : allocate_slow_(*this, arenas, type, size, alignment);
        });
        if (ptr) [[likely]] {
            add_amount_(tla->stats.operations.allocated, align(size, conf_min_alignment));
        }
        return ptr;
    }

    template<class ArenasView, class Fit>
    void* TlaMemoryView::allocate_slow_(TlaMemoryView view, ArenasView arenas, ArenaType type, uint64 size, Fit fit) {
        if (view.reclaim(view.allocator->options.reclaim.max_arenas_per_reclaim)) {
            if (void* ptr = arenas.allocate(size, fit)) {
                return ptr;
            }
        }
        if (void* ptr = view.allocate_from_new_(arenas, type, size, fit)) {
            return ptr;
        }
        // There are no chunks left. Collect everything the tla can give up, the other categories included.
        view.reclaim(no_limit);
        view.release_idle();
        AllocatorView{view.allocator}.trim();
        if (void* ptr = arenas.allocate(size, fit)) {
            return ptr;
        }
        return view.allocate_from_new_(arenas, type, size, fit);
    }

    template<class ArenasView>
    void* TlaMemoryView::allocate_from_new_(ArenasView arenas, ArenaType type, uint64 size, uint64 alignment) {
        // it is too small for the request, otherwise it would have been used
        if (FastArena* idle = arenas.take_idle()) {
            release_chunk_(*this, FastArenaView{idle}.memory());
        }
        // A chunk is aligned to its size, which is not less than the maximum alignment: there is no padding.
        Chunk chunk = acquire_chunk_(type.category, size);
        return chunk ? arenas.allocate_from(create_arena_(chunk, type), size, alignment) : nullptr;
    }

    // Any chunk has a segment for any size of pools, see validate_options.
    inline void* TlaMemoryView::allocate_from_new_(PoolAllocatorView pools, ArenaType type, uint64 size, PoolSize pool_size) {
        Chunk chunk = acquire_chunk_(type.category, pool_size.size());
        return chunk ? pools.allocate_from(create_segment_pool_(chunk, type, PoolGroup::of(pool_size)), size, pool_size) : nullptr;
    }

    inline void* TlaMemoryView::allocate_from_new_(SegmentArenaAllocatorView arenas, ArenaType type, uint64 size, uint64 alignment) {
        Chunk chunk = acquire_chunk_(type.category, intpow2(allocator->limits.segment_arena.segment_size_log2));
        return chunk ? arenas.allocate_from(create_arena_segments_(chunk, type), size, alignment) : nullptr;
    }

    inline void* TlaMemoryView::allocate_batch(ArenaCategory category, uint64 count, uint64 size, uint64 alignment) {
        BatchLayout batch = allocator->limits.batch_layout(category, count, size, alignment);
        void* ptr = batch ? allocate_from_arenas_(category, batch.total_size(), alignment) : nullptr;
        if (!ptr) {
            return nullptr;
        }
        RegionChunkAllocatorView rca = AllocatorView{allocator}.rca(rca_kind(category));
        FastArenaView{(FastArena*)rca.locate_handle(ptr)}.divide(ptr, batch);

        // it is already counted as one allocation
        AmountStats& allocated = tla->stats.operations.allocated;
        counter_add(allocated.count, count - 1);
        counter_sub(allocated.bytes, align(batch.total_size(), conf_min_alignment) - count * align(batch.size, conf_min_alignment));
        return ptr;
    }

    [[gnu::always_inline]] inline ChunkHandle* TlaMemoryView::find_handle(const void* ptr) const {
        // the main rca always exists
        RegionChunkAllocatorView rca{&allocator->rcas[(uint32)RcaKind::Main]};
        return rca.owns(ptr) ? (ChunkHandle*)rca.locate_handle(ptr) : nullptr;
    }

    [[gnu::always_inline]] inline void TlaMemoryView::deallocate_to_segment_arena_(
        ArenaCategory category, ArenaSegments* chunk, void* ptr, uint64 size
    ) {
        if (ArenaSegments* released = segments_(category).deallocate(chunk, ptr, size)) [[unlikely]] {
            release_chunk_(*this, ArenaSegmentsView{released}.memory());
        }
        add_amount_(tla->stats.operations.freed, align(size, conf_min_alignment));
    }

    [[gnu::always_inline]] inline bool TlaMemoryView::deallocate_to_segments(
        ChunkHandle* handle, ArenaType type, void* ptr, uint64 size, uint64 alignment
    ) {
        CUW4_ASSERT(is_alignment(alignment) && is_aligned(ptr, alignment), "invalid free: pointer is not aligned");
        // unlikely: pools go straight on, so the other kind costs them nothing
        if (type.kind != ArenaKind::Pool) [[unlikely]] {
            if (type.kind != ArenaKind::Segment) [[unlikely]] {
                return false;
            }
            deallocate_to_segment_arena_(type.category, (ArenaSegments*)handle, ptr, size ? size : 1);
            return true;
        }
        const uint64 full = full_size(size, alignment);
        if (!allocator->limits.fits_pools(full)) [[unlikely]] {
            return false;
        }
        const PoolSize pool_size = PoolSize::at_least(full);
        SegmentPool* released = pools_(type.category).deallocate((SegmentPool*)handle, ptr, size, pool_size);
        if (released) [[unlikely]] {
            release_chunk_(*this, SegmentPoolView{released}.memory());
        }
        add_amount_(tla->stats.operations.freed, pool_size.size());
        return true;
    }

    // always_inline: otherwise the view is passed through memory
    [[gnu::always_inline]] inline void TlaMemoryView::deallocate(void* ptr, uint64 size, uint64 alignment) {
        RegionChunkAllocatorView rca = AllocatorView{allocator}.find_rca(ptr);
        if (!rca) [[unlikely]] {
            CUW4_ASSERT(is_alignment(alignment) && is_aligned(ptr, alignment), "invalid free: pointer is not aligned");
            ignore_abandoned_(allocator, ptr);
            return;
        }
        auto* handle = (ChunkHandle*)rca.locate_handle(ptr);
        if (tla && handle->header.owner() == tla) {
            deallocate_own(handle, ptr, size, alignment);
        } else {
            deallocate_remote(*this, handle, ptr, size, alignment);
        }
    }

    // always_inline: as above
    [[gnu::always_inline]] inline void TlaMemoryView::deallocate_own(ChunkHandle* handle, void* ptr, uint64 size, uint64 alignment) {
        CUW4_ASSERT(is_alignment(alignment) && is_aligned(ptr, alignment), "invalid free: pointer is not aligned");
        size = size ? size : 1;
        ArenaType type = ArenaType::from_raw(handle->header.type());
        if (type.kind == ArenaKind::Pool) {
            const PoolSize pool_size = allocator->limits.pool_size(size, alignment);
            SegmentPool* released = pools_(type.category).deallocate((SegmentPool*)handle, ptr, size, pool_size);
            if (released) [[unlikely]] {
                release_chunk_(*this, SegmentPoolView{released}.memory());
            }
            add_amount_(tla->stats.operations.freed, pool_size.size());
            return;
        }
        if (type.kind == ArenaKind::Segment) {
            deallocate_to_segment_arena_(type.category, (ArenaSegments*)handle, ptr, size);
            return;
        }
        auto* arena = (FastArena*)handle;
        FastArena* released = with_arenas_(type, [&](auto arenas) { return arenas.deallocate(arena, ptr, size); });
        if (released) [[unlikely]] {
            release_chunk_(*this, FastArenaView{released}.memory());
        }
        add_amount_(tla->stats.operations.freed, align(size, conf_min_alignment));
    }

    // always_inline: a thread that frees what another one allocates must not be slower than it, otherwise their queue is always full
    [[gnu::always_inline]] inline void TlaMemoryView::deallocate_remote(
        TlaMemoryView view, ChunkHandle* handle, void* ptr, uint64 size, uint64 alignment
    ) {
        CUW4_ASSERT(is_alignment(alignment) && is_aligned(ptr, alignment), "invalid free: pointer is not aligned");
        size = size ? size : 1;
        // must be read first: the chunk may be gone right after retire
        const ChunkHeader header = handle->header;
        auto* owner = header.owner<ThreadLocalAllocator>();
        CUW4_CHECK(owner, "invalid free: chunk is not in use");
        RetireReclaimPtr previous;
        uint64 bytes;
        const ArenaKind kind = ArenaType::from_raw(header.type()).kind;
        if (kind == ArenaKind::Pool) {
            const PoolSize pool_size = view.allocator->limits.pool_size(size, alignment);
            previous = retire_chunk({(SegmentPool*)handle}, ptr, size, pool_size);
            bytes = pool_size.size();
        } else {
            if (kind == ArenaKind::Segment) {
                // the arena is retired, not the chunk
                handle = &ArenaSegmentsView{(ArenaSegments*)handle}.shared_arena(ptr)->chunk;
            }
            previous = FastArenaView{(FastArena*)handle}.retire(ptr, size);
            bytes = align(size, conf_min_alignment);
        }
        if (!previous.retired()) {
            (void)ThreadLocalAllocatorView{owner}.retired().retire_ptr(handle, SimpleBackoff{}, ChunkRetireOps{});
        }
        if (view.tla) {
            add_amount_(view.tla->stats.operations.freed_remotely, bytes);
        }
    }

    [[gnu::cold, gnu::noinline]] inline void TlaMemoryView::ignore_abandoned_(Allocator* allocator, const void* ptr) {
        CUW4_CHECK(AllocatorView{allocator}.abandoned(ptr), "invalid free: pointer does not belong to the allocator");
        shared_counter_add(allocator->abandoned_frees, 1);
    }

    inline uint64 TlaMemoryView::reclaim(uint64 max_arenas) {
        uint64 num_reclaimed = reclaim_postponed_(max_arenas);
        RetireReclaimView retired = ThreadLocalAllocatorView{tla}.retired();
        if (tla->postponed.head || !retired.any_retired()) {
            return num_reclaimed;
        }

        tla->postponed = {retired.reclaim().ptr<ChunkHandle>()};
        num_reclaimed += reclaim_postponed_(max_arenas - num_reclaimed);
        // every arena is counted at most once: the next list is taken only when this one is over
        for (ChunkHandle* chunk = tla->postponed.head; chunk; chunk = chunk->next_retired()) {
            counter_add(tla->stats.memory.postponed_arenas, 1);
        }
        return num_reclaimed;
    }

    inline uint64 TlaMemoryView::reclaim_postponed_(uint64 max_arenas) {
        uint64 num_reclaimed = 0;
        while (num_reclaimed < max_arenas) {
            ChunkHandle* handle = tla->postponed.pop();
            if (!handle) {
                break;
            }
            num_reclaimed++;
            if (tla->stats.memory.postponed_arenas) {
                counter_sub(tla->stats.memory.postponed_arenas, 1);
            }

            ArenaType type = ArenaType::from_raw(handle->header.type());
            uint64 bytes;
            switch (type.kind) {
                case ArenaKind::Pool: bytes = reclaim_segment_pool_((SegmentPool*)handle, type); break;
                case ArenaKind::Segment: bytes = reclaim_segment_arena_((FastArena*)handle, type); break;
                default: bytes = reclaim_arena_((FastArena*)handle, type); break;
            }
            add_amount_(tla->stats.operations.reclaimed, bytes);
        }
        return num_reclaimed;
    }

    inline uint64 TlaMemoryView::reclaim_arena_(FastArena* arena, ArenaType type) {
        uint64 used = arena->top - arena->freed;
        FastArena* released = with_arenas_(type, [&](auto arenas) { return arenas.reclaim(arena); });
        uint64 bytes = used - (arena->top - arena->freed);
        if (released) {
            release_chunk_(*this, FastArenaView{released}.memory());
        }
        return bytes;
    }

    inline uint64 TlaMemoryView::reclaim_segment_pool_(SegmentPool* pool, ArenaType type) {
        auto [released, bytes] = pools_(type.category).reclaim(pool);
        if (released) {
            release_chunk_(*this, SegmentPoolView{released}.memory());
        }
        return bytes;
    }

    inline uint64 TlaMemoryView::reclaim_segment_arena_(FastArena* arena, ArenaType type) {
        const uint64 used = arena->top - arena->freed;
        // small arenas are in chunks of the main rca, see uses_segment_arenas
        auto* chunk = (ArenaSegments*)find_handle(arena);
        ArenaSegments* released = segments_(type.category).reclaim(chunk, arena);
        const uint64 bytes = used - (arena->top - arena->freed);
        if (released) {
            release_chunk_(*this, ArenaSegmentsView{released}.memory());
        }
        return bytes;
    }

    inline void TlaMemoryView::release_idle() {
        for (uint32 i = 0; i < num_arena_categories; i++) {
            const auto category = (ArenaCategory)i;
            for (ArenaKind kind : {ArenaKind::Small, ArenaKind::Large}) {
                FastArena* idle = with_arenas_({category, kind}, [](auto arenas) { return arenas.take_idle(); });
                if (idle) {
                    release_chunk_(*this, FastArenaView{idle}.memory());
                }
            }
            while (SegmentPool* idle = pools_(category).take_idle()) {
                release_chunk_(*this, SegmentPoolView{idle}.memory());
            }
            while (ArenaSegments* idle = segments_(category).take_idle()) {
                release_chunk_(*this, ArenaSegmentsView{idle}.memory());
            }
        }
        for (uint32 kind = 0; kind < num_rcas; kind++) {
            trim_cache_((RcaKind)kind, 0);
        }
    }

    inline void TlaMemoryView::trim_cache_(RcaKind kind, uint64 max_size) {
        RegionChunkAllocatorView rca = AllocatorView{allocator}.rca(kind);
        for (uint32 region = conf_max_regions; region-- > 0;) {
            while (tla->stats.memory.cached_chunks[(uint32)kind].bytes > max_size) {
                Chunk chunk = take_cached_chunk_(kind, region);
                if (!chunk) {
                    break;
                }
                return_chunk_(rca, chunk);
            }
        }
    }

    inline uint64 TlaMemoryView::max_cache_size_(RcaKind kind) const {
        const AllocatorOptions& options = allocator->options;
        const RcaConfig& config = kind == RcaKind::Main ? options.rca : options.rca_huge.config;
        if (options.allocator.cache_size_log2 < config.min_chunk_size_log2) {
            return 0;
        }
        uint64 owned = 0;
        for (uint32 category = 0; category < num_arena_categories; category++) {
            if (rca_kind((ArenaCategory)category) == kind) {
                owned += tla->stats.memory.chunks[category].bytes;
            }
        }
        return std::max(owned, intpow2(options.allocator.cache_size_log2));
    }

    inline Chunk TlaMemoryView::take_cached_chunk_(RcaKind kind, uint32 region) {
        ListEntry* entry = list_pop_head(&tla->cached_chunks[(uint32)kind][region]);
        if (!entry) {
            return {};
        }
        Chunk chunk = AllocatorView{allocator}.rca(kind).locate(cuw4_field_to_obj(entry, UnusedChunk, list_entry)->memory);
        sub_amount_(tla->stats.memory.cached_chunks[(uint32)kind], chunk.size);
        return chunk;
    }

    inline Chunk TlaMemoryView::acquire_chunk_(ArenaCategory category, uint64 size) {
        CUW4_ASSERT(ThreadLocalAllocatorView{tla}.busy(), "operation outside of its scope");
        RegionChunkAllocatorView rca = AllocatorView{allocator}.rca(rca_kind(category));
        uint64 owned = tla->stats.memory.chunks[(uint32)category].bytes;
        uint64 demand = std::clamp(divpow2(owned, conf_chunk_share_log2), size, rca.max_chunk_size());
        const uint32 smallest = rca.find_region(size);
        const uint32 preferred = rca.find_region(demand);

        // from the preferred size up, then down to the smallest one
        auto search = [&](auto&& take) {
            Chunk chunk;
            for (uint32 region = preferred; region < rca.num_regions() && !chunk; region++) {
                chunk = take(region);
            }
            for (uint32 region = preferred; region > smallest && !chunk; region--) {
                chunk = take(region - 1);
            }
            return chunk;
        };

        Chunk chunk = search([&](uint32 region) { return take_cached_chunk_(rca_kind(category), region); });
        if (chunk) {
            return chunk;
        }

        chunk = search([&](uint32 region) { return rca.allocate(region, tla->id); });
        if (chunk && rca.chunk_shadow()) {
            rca.chunk_shadow().set_owner(chunk.location.handle, tla);
        }
        return chunk;
    }

    inline FastArena* TlaMemoryView::create_arena_(const Chunk& chunk, ArenaType type) {
        FastArenaView arena = FastArenaView::create(chunk.handle, {
            .owner = tla,
            .type = type.raw(),
            .memory = chunk.memory,
            .memory_size = chunk.size,
            .shadow = chunk.shadow,
        });
        CUW4_CHECK(arena, "cannot create an arena in a chunk");
        add_amount_(tla->stats.memory.chunks[(uint32)type.category], chunk.size);
        return arena.arena;
    }

    inline SegmentPool* TlaMemoryView::create_segment_pool_(const Chunk& chunk, ArenaType type, uint32 group) {
        SegmentPoolView pool = SegmentPoolView::create(chunk.handle, {
            .owner = tla,
            .type = type.raw(),
            .memory = chunk.memory,
            .memory_size = chunk.size,
            .segment_size_log2 = allocator->limits.pool.segment_size_log2_of(group, intlog2(chunk.size)),
            .group = group,
            .shadow = chunk.shadow,
        });
        CUW4_CHECK(pool, "cannot create a segment pool in a chunk");
        add_amount_(tla->stats.memory.chunks[(uint32)type.category], chunk.size);
        return pool.pool;
    }

    inline ArenaSegments* TlaMemoryView::create_arena_segments_(const Chunk& chunk, ArenaType type) {
        ArenaSegmentsView segments = ArenaSegmentsView::create(chunk.handle, {
            .owner = tla,
            .type = type.raw(),
            .memory = chunk.memory,
            .memory_size = chunk.size,
            .segment_size_log2 = allocator->limits.segment_arena.segment_size_log2,
            .shadow = chunk.shadow,
        });
        CUW4_CHECK(segments, "cannot divide a chunk into arenas");
        add_amount_(tla->stats.memory.chunks[(uint32)type.category], chunk.size);
        return segments.segments;
    }

    CUW4_RARE_CALL [[gnu::noinline]] inline void TlaMemoryView::release_chunk_(TlaMemoryView view, const void* memory) {
        auto [allocator, tla] = view;
        CUW4_ASSERT(ThreadLocalAllocatorView{tla}.busy(), "operation outside of its scope");
        RegionChunkAllocatorView rca = AllocatorView{allocator}.find_rca(memory);
        Chunk chunk = rca.locate(memory);
        ArenaCategory category = ArenaType::from_raw(((ChunkHandle*)chunk.handle.ptr)->header.type()).category;
        RcaKind kind = rca_kind(category);
        sub_amount_(tla->stats.memory.chunks[(uint32)category], chunk.size);

        if (chunk.size > intpow2(allocator->options.allocator.max_cached_chunk_size_log2)) {
            view.return_chunk_(rca, chunk);
            return;
        }
        auto* unused = new (chunk.handle.ptr) UnusedChunk{.memory = chunk.memory};
        list_push_head(&tla->cached_chunks[(uint32)kind][chunk.location.region], &unused->list_entry);
        add_amount_(tla->stats.memory.cached_chunks[(uint32)kind], chunk.size);
        view.trim_cache_(kind, view.max_cache_size_(kind));
    }

    inline void TlaMemoryView::return_chunk_(RegionChunkAllocatorView rca, const Chunk& chunk) {
        if (rca.chunk_shadow()) {
            rca.chunk_shadow().reset_owner(chunk.location.handle, tla);
        }
        // a free into a released chunk is detected by the empty header
        *(ChunkHeader*)chunk.handle.ptr = {};
        rca.deallocate(chunk, tla->id);
    }
}
