#pragma once

#include <algorithm>
#include <utility>

#include "cuw4/alloc/tla_view.hpp"
#include "cuw4/atomic/counter.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/backoff.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/conf.hpp"
#include "cuw4/base/raw_io.hpp"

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
        }
        CUW4_ABORT("invalid kind of an arena");
    }

    inline void* TlaMemoryView::allocate(ArenaCategory category, uint64 size, uint64 alignment) {
        const AllocatorLimits& limits = allocator->limits;
        size = size ? size : 1;
        if (!limits.allow(category, size, alignment)) [[unlikely]] {
            return nullptr;
        }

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

    // Static: a view whose address is taken would have to live in memory, that is a cost for the hot path.
    template<class ArenasView>
    void* TlaMemoryView::allocate_slow_(
        TlaMemoryView view, ArenasView arenas, ArenaType type, uint64 size, uint64 alignment
    ) {
        if (view.reclaim(view.allocator->options.reclaim.max_arenas_per_reclaim)) {
            if (void* ptr = arenas.allocate(size, alignment)) {
                return ptr;
            }
        }
        if (void* ptr = view.allocate_from_new_(arenas, type, size, alignment)) {
            return ptr;
        }
        // There are no chunks left. Collect everything the tla can give up, the other categories included.
        view.reclaim(no_limit);
        view.release_idle();
        if (void* ptr = arenas.allocate(size, alignment)) {
            return ptr;
        }
        return view.allocate_from_new_(arenas, type, size, alignment);
    }

    template<class ArenasView>
    void* TlaMemoryView::allocate_from_new_(ArenasView arenas, ArenaType type, uint64 size, uint64 alignment) {
        // it is too small for the request, otherwise it would have been used
        if (FastArena* idle = arenas.take_idle()) {
            release_arena_(*this, idle);
        }
        // A chunk is aligned to its size, which is not less than the maximum alignment: there is no padding.
        Chunk chunk = acquire_chunk_(type.category, size);
        return chunk ? arenas.allocate_from(create_arena_(chunk, type), size, alignment) : nullptr;
    }

    inline void* TlaMemoryView::allocate_batch(ArenaCategory category, uint64 count, uint64 size, uint64 alignment) {
        BatchLayout batch = allocator->limits.batch_layout(category, count, size, alignment);
        void* ptr = batch ? allocate(category, batch.total_size(), alignment) : nullptr;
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

    // always_inline: otherwise the view is passed through memory
    [[gnu::always_inline]] inline void TlaMemoryView::deallocate(void* ptr, uint64 size, [[maybe_unused]] uint64 alignment) {
        CUW4_ASSERT(is_alignment(alignment) && is_aligned(ptr, alignment), "invalid free: pointer is not aligned");
        size = size ? size : 1;
        RegionChunkAllocatorView rca = AllocatorView{allocator}.find_rca(ptr);
        if (!rca) [[unlikely]] {
            ignore_abandoned_(allocator, ptr);
            return;
        }

        auto* arena = (FastArena*)rca.locate_handle(ptr);
        if (tla && FastArenaView{arena}.header().owner() == tla) [[likely]] {
            deallocate_own_(arena, ptr, size);
        } else {
            deallocate_remote_(tla, arena, ptr, size);
        }
    }

    inline void TlaMemoryView::deallocate_own_(FastArena* arena, void* ptr, uint64 size) {
        ArenaType type = ArenaType::from_raw(FastArenaView{arena}.header().type());
        FastArena* released = with_arenas_(type, [&](auto arenas) { return arenas.deallocate(arena, ptr, size); });
        if (released) [[unlikely]] {
            release_arena_(*this, released);
        }
        add_amount_(tla->stats.operations.freed, align(size, conf_min_alignment));
    }

    // always_inline: a thread that frees what another one allocates must not be slower than it, otherwise their queue is always full
    [[gnu::always_inline]] inline void TlaMemoryView::deallocate_remote_(
        ThreadLocalAllocator* tla, FastArena* arena, void* ptr, uint64 size
    ) {
        // must be read first: the arena may be gone right after retire
        auto* owner = FastArenaView{arena}.header().owner<ThreadLocalAllocator>();
        CUW4_CHECK(owner, "invalid free: chunk is not in use");
        if (!FastArenaView{arena}.retire(ptr, size).retired()) {
            (void)ThreadLocalAllocatorView{owner}.retired().retire_ptr(arena, SimpleBackoff{}, ChunkRetireOps{});
        }
        if (tla) {
            add_amount_(tla->stats.operations.freed_remotely, align(size, conf_min_alignment));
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
        for (ChunkHandle* chunk = tla->postponed.head; chunk; chunk = chunk->next_retired) {
            counter_add(tla->stats.memory.postponed_arenas, 1);
        }
        return num_reclaimed;
    }

    inline uint64 TlaMemoryView::reclaim_postponed_(uint64 max_arenas) {
        uint64 num_reclaimed = 0;
        while (num_reclaimed < max_arenas) {
            auto* arena = (FastArena*)tla->postponed.pop();
            if (!arena) {
                break;
            }
            num_reclaimed++;
            if (tla->stats.memory.postponed_arenas) {
                counter_sub(tla->stats.memory.postponed_arenas, 1);
            }

            uint64 used = arena->top - arena->freed;
            ArenaType type = ArenaType::from_raw(FastArenaView{arena}.header().type());
            FastArena* released = with_arenas_(type, [&](auto arenas) { return arenas.reclaim(arena); });
            add_amount_(tla->stats.operations.reclaimed, used - (arena->top - arena->freed));
            if (released) {
                release_arena_(*this, released);
            }
        }
        return num_reclaimed;
    }

    inline void TlaMemoryView::release_idle() {
        for (uint32 raw_type = 0; raw_type < num_arena_categories * num_arena_kinds; raw_type++) {
            FastArena* idle = with_arenas_(ArenaType::from_raw(raw_type), [](auto arenas) { return arenas.take_idle(); });
            if (idle) {
                release_arena_(*this, idle);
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
                release_chunk_(rca, chunk);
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
        FastArena* arena = entry_to_arena(list_pop_head(&tla->cached_arenas[(uint32)kind][region]));
        if (!arena) {
            return {};
        }
        Chunk chunk = AllocatorView{allocator}.rca(kind).locate(FastArenaView{arena}.memory());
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

    [[gnu::noinline]] inline void TlaMemoryView::release_arena_(TlaMemoryView memory, FastArena* arena) {
        auto [allocator, tla] = memory;
        CUW4_ASSERT(ThreadLocalAllocatorView{tla}.busy(), "operation outside of its scope");
        FastArenaView view{arena};
        ArenaCategory category = ArenaType::from_raw(view.header().type()).category;
        RcaKind kind = rca_kind(category);
        Chunk chunk = AllocatorView{allocator}.rca(kind).locate(view.memory());
        sub_amount_(tla->stats.memory.chunks[(uint32)category], chunk.size);

        if (chunk.size > intpow2(allocator->options.allocator.max_cached_chunk_size_log2)) {
            memory.release_chunk_(AllocatorView{allocator}.rca(kind), chunk);
            return;
        }
        list_push_head(&tla->cached_arenas[(uint32)kind][chunk.location.region], &arena->list_entry);
        add_amount_(tla->stats.memory.cached_chunks[(uint32)kind], chunk.size);
        memory.trim_cache_(kind, memory.max_cache_size_(kind));
    }

    inline void TlaMemoryView::release_chunk_(RegionChunkAllocatorView rca, const Chunk& chunk) {
        if (rca.chunk_shadow()) {
            rca.chunk_shadow().reset_owner(chunk.location.handle, tla);
        }
        // a free into a released chunk is detected by the empty header
        *(ChunkHeader*)chunk.handle.ptr = {};
        rca.deallocate(chunk);
    }
}
