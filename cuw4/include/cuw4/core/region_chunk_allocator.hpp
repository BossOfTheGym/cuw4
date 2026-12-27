#pragma once

// Region chunk allocator (rca): gives out chunks, big blocks of memory whose sizes are powers of two. See region_specs.hpp for
// the geometry and region_pools.hpp for the search of a free chunk.
//
// * A chunk is aligned to its size. Any pointer into it is enough to find the chunk, its handle and its shadow.
// * A handle is a cell of conf_handle_size bytes for the metadata of whoever uses the chunk.
// * Content of a new chunk and its handle is unspecified.
// * The shadow of a chunk is memory for diagnostics of its allocations, see alloc_shadow.hpp. It is committed and decommitted together with
//   the chunk. A new chunk has a zeroed shadow or, if the memory was not given back to the system, the one that the previous user has left.
//
// Memory: the caller provides all of it and releases it afterwards, there is nothing to destroy. The rca commits and decommits only
// chunks and their shadows. Failure of commit is a failure of allocation, the rca stays usable. If the heap is shared commit
// does nothing (see vmem.hpp), so lack of regular memory shows itself on access.
//
// Cache: a region keeps a few released chunks committed, whoever needs a chunk takes them first, see region_cache_size_log2 and
// region_pools.hpp. trim gives them back to the system. There is no cache if released chunks stay committed anyway.
//
// Pages of the chunks are selected by page_size_log2:
// * 12: regular.
// * 21: transparent huge pages. Regular if the system does not have them.
// * other: explicit huge pages (hugetlb) if the heap is shared and the system supports the size, otherwise regular.
//   They are allocated when a chunk is committed, it fails if there are no free ones. Chunks are never decommitted then, as if
//   retain was on. Pages obtained by a failed commit are kept for the next attempt.
//
// Threads: everything may be called by any thread, in a shared heap also of any forked process. A chunk belongs to the caller
// from allocate to deallocate. What was written to its handle before deallocate is visible after the next allocate.
//
// Death of a process in a shared heap: the rca stays usable at any point. A chunk that was being allocated or deallocated
// by a killed thread is lost forever together with its memory, it may be counted in the statistics or not. Chunks that were
// allocated remain allocated, it is up to the owner of the metadata to find them.
//
// After fork of a private heap the copy in the child may be inconsistent. Only owns and locate can be used there.
//
// asan: handles of released chunks are poisoned, but only in a private heap: poisoning is local to a process. The caller unpoisons
// them if the memory outlives the rca.

#include "cuw4/base/memory.hpp"
#include "cuw4/core/chunk_shadow.hpp"
#include "cuw4/core/rca_config.hpp"
#include "cuw4/core/region_pools.hpp"
#include "cuw4/core/region_specs.hpp"
#include "cuw4/sys/heap_sharing.hpp"
#include "cuw4/sys/vmem.hpp"

namespace cuw4 {
    // Memory that the rca needs, the size is zero for diagnostics that are off.
    struct RcaLayout {
        uint64 regions_size{}; // reserved
        uint64 regions_alignment{};
        uint64 handles_size{}; // committed, aligned to the cacheline
        uint64 links_size{};   // committed, aligned to uint32
        uint64 shadow_size{};  // reserved and zeroed, aligned to the page
        uint64 owners_size{};  // committed and zeroed, aligned to a pointer
    };

    // Empty layout if the config is invalid.
    RcaLayout rca_layout(const RcaConfig& config, const RcaDiagnostics& diagnostics);

    struct RegionChunkAllocatorConfig {
        RcaConfig rca{};
        RcaDiagnostics diagnostics{};
        HeapSharing sharing{};

        // satisfies rca_layout(rca, diagnostics)
        Memory regions{};
        Memory handles{};
        Memory links{};
        Memory shadow{};
        Memory owners{};
    };

    struct Chunk {
        explicit operator bool() const {
            return memory;
        }

        void* memory{};
        uint64 size{};
        Memory handle{};
        Memory shadow{}; // for the allocation shadow, empty if it is off
        ChunkLocation location{};
    };

    struct RcaRegionStats {
        uint64 total{};
        uint64 used{};
        uint64 committed{}; // used, retained and cached
    };

    struct RcaStats {
        uint64 num_regions{};
        RcaRegionStats regions[conf_max_regions]{};
    };

    struct RegionChunkAllocator {
        // Immutable. The first cacheline is all that is needed to find the handle of a chunk, it is read on every deallocation.
        void* regions{};
        void* handles{};
        RegionSpecs specs{};
        uint32* links{};
        void* shadow{};                 // nullptr if it is off
        ChunkShadowView chunk_shadow{}; // falsy if it is off
        HeapSharing sharing{};
        VMemPages pages{};
        bool keep_committed{};

        RegionPools pools{};
    };

    struct RegionChunkAllocatorView {
        // Falsy view if the config is invalid.
        static RegionChunkAllocatorView create(Memory memory, const RegionChunkAllocatorConfig& config);

        // Hint is any number that differs between threads, it reduces contention. Empty chunk if the region is exhausted, if
        // there is no memory or if there is no such region.
        [[nodiscard]] Chunk allocate(uint32 region, uint32 hint);
        void deallocate(const Chunk& chunk, uint32 hint);
        // Gives cached chunks of all regions back to the system.
        void trim();

        // Chunk that contains the pointer, the pointer must belong to the rca. Does not tell if the chunk is in use.
        Chunk locate(const void* ptr) const;
        // only the handle of the chunk, for the hot path
        void* locate_handle(const void* ptr) const;
        bool owns(const void* ptr) const;

        // Region with the smallest chunks that fit the size, num_regions() if there is none.
        uint32 find_region(uint64 size) const {
            return rca->specs.find_region(size);
        }

        uint32 num_regions() const {
            return (uint32)rca->specs.num_regions;
        }

        uint64 max_chunk_size() const {
            return intpow2(rca->specs.chunk_size_log2(num_regions() - 1));
        }

        // Pages that are really used.
        VMemPages pages() const {
            return rca->pages;
        }

        // Owners of chunks, maintained by the users of the rca. Falsy if it is off.
        ChunkShadowView chunk_shadow() const {
            return rca->chunk_shadow;
        }

        // Numbers are not consistent with each other if the rca is in use.
        RcaStats stats() const;

        explicit operator bool() const {
            return rca;
        }

        Chunk chunk_(const ChunkLocation& location) const;
        void* handle_(uint64 handle) const;
        // to the lists
        void release_(const Chunk& chunk);
        bool commit_(const Chunk& chunk);
        void decommit_(const Chunk& chunk);

        RegionPoolsView pools_() const {
            return {&rca->pools, &rca->specs, rca->links};
        }

        // makes regions use the requested pages if it is possible, returns what is used
        static VMemPages setup_pages_(void* regions, uint64 size, uint64 page_size_log2, HeapSharing sharing);

        RegionChunkAllocator* rca{};
    };
}

#include "cuw4/core/region_chunk_allocator.impl.hpp"
