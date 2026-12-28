#pragma once

// Memory operations of a thread. Glue: the tla provides arenas and pools, the allocator provides chunks.
//
// * Any size and alignment within the limits is supported, see AllocatorLimits. Everything else gives nullptr. Size zero is treated as 1.
// * A request goes to segments if it is not too big, see AllocatorLimits::fits_segments. The category tells what they are: pools or small
//   arenas, see arena_category.hpp. Otherwise a request goes to small arenas if both its size and its alignment do not exceed the cutoff, the
//   rest goes to large ones.
// * What was passed to allocate is passed to deallocate. The type of the chunk tells what the memory was allocated from, not the request.
// * A batch is found and allocated as one request of its whole size, then the arena divides it. Its pieces are usual allocations. A batch never
//   goes to segments: pools have nothing to divide.
//
// Threads: the caller owns the tla and surrounds every operation with TlaOperationScope. A thread without a tla (nullptr) may
// only deallocate.
//
// Free: a chunk header tells which tla the memory belongs to. If it is not the tla of the caller the memory is retired, the owner
// gets it back with reclaim. See retire_reclaim.hpp and segment_retire.hpp.
//
// Chunks: an arena, a segment pool or a chunk with small arenas that is not needed anymore gives its chunk to the cache of the tla. There is a
// separate cache for each rca.
// It may hold as much memory as the tla has in use in chunks of this rca, but at least the size from the options. So a tla that
// allocates as much as it frees does not bother the system, and memory is given back when less than a half of it is in use. Chunks greater
// than max_cached_chunk_size_log2 are never cached. The size of a new chunk is a small part of the memory the category owns: small
// chunks become empty sooner, big ones keep the number of chunks logarithmic. If there are no chunks of the preferred size, any size that
// fits the request is used.
//
// Process that ends while one of its threads is in the middle of an operation in a shared heap: the tla of the thread is corrupted, that
// is what `busy` is for. It does not matter if the process is killed or exits, see tla_registry.hpp. Other tlas stay valid. If the thread
// was freeing memory of another tla, that arena, segment or segment pool may never be reclaimed: its memory is lost and its tla never becomes
// empty, but the tla can still be used by others.

#include "cuw4/alloc/allocator.hpp"
#include "cuw4/alloc/thread_local_allocator.hpp"
#include "cuw4/atomic/counter.hpp"

namespace cuw4 {
    struct TlaMemoryView {
        static constexpr uint64 no_limit = ~uint64{};

        // nullptr if the request is out of limits or if there is no memory
        [[nodiscard]] void* allocate(ArenaCategory category, uint64 size, uint64 alignment);

        // `count` allocations, the distance between them is the size rounded up to the alignment, but at least to conf_min_alignment.
        // nullptr if the count is zero, if the whole batch is out of limits or if there is no memory.
        [[nodiscard]] void* allocate_batch(ArenaCategory category, uint64 count, uint64 size, uint64 alignment);

        // Any pointer returned by any thread, category does not matter. A pointer of an abandoned allocator is ignored and counted.
        // Aborts if the pointer does not belong to the allocator, nullptr included.
        void deallocate(void* ptr, uint64 size, uint64 alignment);

        // Hot paths of the two functions above: a small request that a segment of the tla has a place for, a free into a segment of the tla.
        // nullptr or false: nothing has been done, call the function above. An allocation also gets the full_size of the request, it must
        // satisfy AllocatorLimits::fits_segments. The alignment must be valid.
        // A free is the same as deallocate_own, see below. The type is the one in the header: the caller has just read it to find the owner.
        [[nodiscard]] void* allocate_from_segments(ArenaCategory category, uint64 size, uint64 alignment, uint64 full);
        [[nodiscard]] bool deallocate_to_segments(ChunkHandle* handle, ArenaType type, void* ptr, uint64 size, uint64 alignment);

        // Parts of deallocate, so that nothing is done twice after the hot path.
        // Handle of the chunk the pointer belongs to if it is a chunk of the main rca, otherwise nullptr.
        ChunkHandle* find_handle(const void* ptr) const;
        // the pointer belongs to the chunk, the owner of the chunk is the tla
        void deallocate_own(ChunkHandle* handle, void* ptr, uint64 size, uint64 alignment);
        // the owner is another tla or there is none, which is an error; the caller may have no tla
        static void deallocate_remote(TlaMemoryView view, ChunkHandle* handle, void* ptr, uint64 size, uint64 alignment);

        // Takes back memory freed by other threads. Arenas and segment pools that exceed the limit are postponed until the next call.
        // Returns the number of processed ones.
        uint64 reclaim(uint64 max_arenas);

        // Returns chunks that are not in use to the rca.
        void release_idle();

        ThreadStats stats() const {
            return copy_counters(tla->stats);
        }

        explicit operator bool() const {
            return allocator && tla;
        }

        void* allocate_from_arenas_(ArenaCategory category, uint64 size, uint64 alignment);

        // `fit` is what the allocator of the type needs besides the size: the alignment or, if it is a pool allocator, PoolSize.
        //
        // Static: a view whose address is taken would have to live in memory, that is a cost for the hot path.
        // gcc ignores noinline if only the definition has it.
        template<class ArenasView, class Fit>
        [[gnu::noinline]] static void* allocate_slow_(TlaMemoryView view, ArenasView arenas, ArenaType type, uint64 size, Fit fit);
        template<class ArenasView>
        void* allocate_from_new_(ArenasView arenas, ArenaType type, uint64 size, uint64 alignment);
        void* allocate_from_new_(PoolAllocatorView pools, ArenaType type, uint64 size, PoolSize pool_size);
        void* allocate_from_new_(SegmentArenaAllocatorView arenas, ArenaType type, uint64 size, uint64 alignment);

        PoolAllocatorView pools_(ArenaCategory category) const {
            return {&tla->arenas[(uint32)category].pools};
        }

        SegmentArenaAllocatorView segments_(ArenaCategory category) const {
            return {&tla->arenas[(uint32)category].segments};
        }

        // the size must not be zero
        void deallocate_to_segment_arena_(ArenaCategory category, ArenaSegments* chunk, void* ptr, uint64 size);

        // calls function(ArenaAllocatorView) for the arena allocator of the type
        template<class Function>
        auto with_arenas_(ArenaType type, Function&& function);

        static void ignore_abandoned_(Allocator* allocator, const void* ptr);
        uint64 reclaim_postponed_(uint64 max_arenas);
        // all of them return the number of bytes that other threads have freed
        uint64 reclaim_arena_(FastArena* arena, ArenaType type);
        uint64 reclaim_segment_pool_(SegmentPool* pool, ArenaType type);
        uint64 reclaim_segment_arena_(FastArena* arena, ArenaType type);

        Chunk acquire_chunk_(ArenaCategory category, uint64 size);
        // empty if there are none
        Chunk take_cached_chunk_(RcaKind kind, uint32 region);
        // gives chunks to the rca until its cache fits the size, the biggest ones first
        void trim_cache_(RcaKind kind, uint64 max_size);
        uint64 max_cache_size_(RcaKind kind) const;
        FastArena* create_arena_(const Chunk& chunk, ArenaType type);
        SegmentPool* create_segment_pool_(const Chunk& chunk, ArenaType type, uint32 group);
        ArenaSegments* create_arena_segments_(const Chunk& chunk, ArenaType type);
        // The arena, the segment pool or the chunk with small arenas with this memory is not needed anymore. Its chunk goes to the cache or, if
        // it is too big for it, to the rca.
        CUW4_RARE_CALL static void release_chunk_(TlaMemoryView view, const void* memory);
        void return_chunk_(RegionChunkAllocatorView rca, const Chunk& chunk);

        Allocator* allocator{};
        ThreadLocalAllocator* tla{};
    };
}

#include "cuw4/alloc/tla_view.impl.hpp"
