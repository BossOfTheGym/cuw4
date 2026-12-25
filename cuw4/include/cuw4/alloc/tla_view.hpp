#pragma once

// Memory operations of a thread. Glue: the tla provides arenas, the allocator provides chunks.
//
// * Any size and alignment within the limits is supported, see AllocatorLimits. Everything else gives nullptr. Size zero is treated as 1.
// * A request goes to small arenas if both its size and its alignment do not exceed the cutoff, otherwise to large ones.
// * Every alignment has its own arenas, both small and large. A size is rounded up to the alignment.
// * What was passed to allocate is passed to deallocate.
//
// Threads: the caller owns the tla and surrounds every operation with TlaOperationScope. A thread without a tla (nullptr) may
// only deallocate.
//
// Free: a chunk header tells which tla the memory belongs to. If it is not the tla of the caller the memory is retired, the owner
// gets it back with reclaim. See retire_reclaim.hpp.
//
// Chunks: an arena that is not needed anymore gives its chunk to the cache of the tla. There is a separate cache for each rca. It may
// hold as much memory as the arenas of the tla own in chunks of this rca, but at least the size from the options. So a tla that
// allocates as much as it frees does not bother the system, and memory is given back when less than a half of it is in use. The size of
// a new chunk is a small part of the memory the category owns: small chunks become empty sooner, big ones keep the number of chunks
// logarithmic. If there are no chunks of the preferred size, any size that fits the request is used.
// The current arena of every arena allocator keeps its chunk even if it is empty, so there may be an idle chunk per category, kind and
// alignment. They are given up if there are no chunks left, or by release_idle.
//
// Process that ends while one of its threads is in the middle of an operation in a shared heap: the tla of the thread is corrupted, that
// is what `busy` is for. It does not matter if the process is killed or exits, see tla_registry.hpp. Other tlas stay valid. If the thread
// was freeing memory of another tla, that arena may never be reclaimed: its memory is lost and its tla never becomes empty, but the tla can
// still be used by others.

#include "cuw4/alloc/allocator.hpp"
#include "cuw4/alloc/thread_local_allocator.hpp"
#include "cuw4/atomic/counter.hpp"

namespace cuw4 {
    struct TlaMemoryView {
        static constexpr uint64 no_limit = ~uint64{};
        // a new chunk is not greater than this part of the memory of its category, unless the request demands it
        static constexpr uint64 chunk_share_log2 = 6;

        // nullptr if the request is out of limits or if there is no memory
        [[nodiscard]] void* allocate(ArenaCategory category, uint64 size, uint64 alignment);

        // Any pointer returned by any thread, category does not matter. A pointer of an abandoned allocator is ignored and counted.
        // Aborts if the pointer does not belong to the allocator, nullptr included.
        void deallocate(void* ptr, uint64 size, uint64 alignment);

        // Takes back memory freed by other threads. Arenas that exceed the limit are postponed until the next call.
        // Returns the number of processed arenas.
        uint64 reclaim(uint64 max_arenas);

        // Returns chunks that are not in use to the rca.
        void release_idle();

        ThreadStats stats() const {
            return copy_counters(tla->stats);
        }

        explicit operator bool() const {
            return allocator && tla;
        }

        // Static: a view whose address is taken would have to live in memory, that is a cost for the hot path.
        // gcc ignores noinline if only the definition has it.
        template<class ArenasView>
        [[gnu::noinline]] static void* allocate_slow_(
            TlaMemoryView view, ArenasView arenas, ArenaType type, uint64 size, uint64 alignment
        );
        template<class ArenasView>
        void* allocate_from_new_(ArenasView arenas, ArenaType type, uint64 size, uint64 alignment);

        // calls function(ArenaAllocatorView) for the arena allocator of the type and the alignment
        template<class Function>
        auto with_arenas_(ArenaType type, uint64 alignment, Function&& function);

        void deallocate_own_(FastArena* arena, void* ptr, uint64 size);
        // the caller may have no tla
        static void deallocate_remote_(ThreadLocalAllocator* tla, FastArena* arena, void* ptr, uint64 size);
        static void ignore_abandoned_(Allocator* allocator, const void* ptr);
        uint64 reclaim_postponed_(uint64 max_arenas);

        Chunk acquire_chunk_(ArenaCategory category, uint64 size);
        // empty if there are none
        Chunk take_cached_chunk_(RcaKind kind, uint32 region);
        // gives chunks to the rca until its cache fits the size, the biggest ones first
        void trim_cache_(RcaKind kind, uint64 max_size);
        uint64 max_cache_size_(RcaKind kind) const;
        FastArena* create_arena_(const Chunk& chunk, ArenaType type, uint64 alignment);
        // the chunk goes to the cache
        static void release_arena_(TlaMemoryView memory, FastArena* arena);
        void release_chunk_(RegionChunkAllocatorView rca, const Chunk& chunk);

        Allocator* allocator{};
        ThreadLocalAllocator* tla{};
    };
}

#include "cuw4/alloc/tla_view.impl.hpp"
