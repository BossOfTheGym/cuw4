#pragma once

// Segment pool: a chunk of the rca that is divided into segments. It gives them out, each one is used for chunks of one size, an empty one
// can be used for another size. See segment_layout.hpp for the layout and segment_chunk_pool.hpp for a segment.
//
// * SegmentPool is the handle of the chunk of the rca. Handles of segments are inside of the chunk, at its beginning.
// * Segments that were used before are given out first, the last one that was released goes first.
// * Handles of segments that belong to nobody are zeroed, so a free of any address in the chunk is verified.
// * The chunk of the rca can be used for something else as soon as the pool is empty, there is nothing to destroy. asan: what is not given
//   out is poisoned, also afterwards, see fast_arena.hpp.
// * Poisoning: it is local to a process, and the memory of the handles may be poisoned in a process that used it before as a part of an arena.
//   So a handle is unpoisoned when it is found by a pointer or in a list of retired ones. Whoever has it in a list of its own, together with
//   other segments, calls unpoison_handles when the list passes to another process.
//
// Threads: everything is called by the owner thread, except for header, memory and segment. What other threads do to free memory is in
// segment_retire.hpp.

#include <type_traits>

#include "cuw4/base/conf.hpp"
#include "cuw4/base/list.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/alloc_shadow.hpp"
#include "cuw4/core/chunk_handle.hpp"
#include "cuw4/core/segment_chunk_pool.hpp"
#include "cuw4/core/segment_layout.hpp"

namespace cuw4 {
    struct alignas(conf_cacheline) SegmentPool {
        // Immutable, read by every free of any thread.
        ChunkHandle chunk{};
        void* memory{};
        AllocRecord* records{}; // nullptr if diagnostics are off
        SegmentLayout layout{};
        void* reserved{}; // place behind the handles of segments, see segment_layout.hpp

        // Used by the owner thread only, when a whole segment is given out or released.
        alignas(conf_cacheline) ListEntry list_entry{}; // for whoever keeps the pool
        ListEntry free{};                               // list of segments
        uint32 top{};                                   // the first segment that was never used
        uint32 num_used{};

        // Written by all threads.
        alignas(conf_cacheline) RetireReclaimPtr retired{}; // atomic, the list of segments
        ChunkHandle* next_retired{};                        // belongs to whoever retires or reclaims the chunk, protected by the retired flag
    };

    static_assert(sizeof(SegmentPool) == conf_handle_size && std::is_trivially_copyable_v<SegmentPool>);
    static_assert(offsetof(SegmentPool, chunk) == 0);
    static_assert(offsetof(SegmentPool, next_retired) == ChunkHandle::next_retired_offset);

    struct SegmentPoolConfig {
        void* owner{};              // aligned to conf_owner_alignment
        uint32 type{};              // less than ChunkHeader::num_types
        void* memory{};             // aligned to the size of a segment
        uint64 memory_size{};       // multiple of the size of a segment, not greater than the maximum chunk size
        uint64 segment_size_log2{};
        uint64 reserved_size{};     // see segment_layout.hpp
        Memory shadow{};            // see alloc_shadow.hpp, empty if diagnostics are off
    };

    struct SegmentPoolView {
        // Falsy view if the config is invalid.
        static SegmentPoolView create(Memory handle, const SegmentPoolConfig& config);

        // An empty segment for chunks of the size. nullptr if there is no free one or if the size does not fit into the only one
        // that is left, the one behind the handles.
        [[nodiscard]] SegmentChunkPool* acquire(PoolSize size);
        // the segment must be empty
        void release(SegmentChunkPool* segment);

        // Handle of the segment that contains the pointer, the pointer must belong to the chunk of the rca.
        SegmentChunkPool* segment(const void* ptr) const {
            SegmentChunkPool* segment = segment_(divpow2((uint64)subptr(ptr, pool->memory), pool->layout.segment_size_log2));
            unpoison_memory(segment, sizeof(SegmentChunkPool));
            return segment;
        }

        // Handle of a segment by its number, see segment_layout.hpp. It is zeroed if nobody uses the segment.
        SegmentChunkPool* segment_at(uint32 index) const {
            SegmentChunkPool* segment = segment_(index);
            unpoison_memory(segment, sizeof(SegmentChunkPool));
            return segment;
        }

        // all handles of the pool and the reserved place, see the top of the file
        void unpoison_handles() const {
            unpoison_memory(pool->memory, pool->layout.taken_size());
        }

        // no segment is in use
        bool empty() const {
            return pool->num_used == 0;
        }

        // every segment is in use, except for those that are taken by handles completely
        bool full() const {
            return pool->top == pool->layout.num_segments() && list_empty(&pool->free);
        }

        uint32 num_used() const {
            return pool->num_used;
        }

        const ChunkHeader& header() const {
            return pool->chunk.header;
        }

        void* memory() const {
            return pool->memory;
        }

        // not initialized by the pool, except that it is not poisoned
        void* reserved() const {
            return pool->reserved;
        }

        const SegmentLayout& layout() const {
            return pool->layout;
        }

        explicit operator bool() const {
            return pool;
        }

        SegmentChunkPool* segment_(uint64 index) const {
            return (SegmentChunkPool*)pool->memory + index;
        }

        uint32 index_(const SegmentChunkPool* segment) const {
            return (uint32)(segment - (SegmentChunkPool*)pool->memory);
        }

        // extracts a free segment or takes the next one that was never used
        SegmentChunkPool* find_(PoolSize size);
        // the size must fit
        void start_(SegmentChunkPool* segment, PoolSize size);

        SegmentPool* pool{};
    };
}

#include "cuw4/core/segment_pool.impl.hpp"
