#pragma once

// Handle of a segment: gives out its chunks, all of them have one size. Segments themselves are given out by a segment pool, see
// segment_pool.hpp. Which chunks belong to a segment is described in segment_layout.hpp.
//
//     memory       first                 top            end
//     | not used   | given out or free   | never used   | rest |      everything is a number of a chunk, except for memory
//
// * Free chunks are linked through their first 8 bytes, the last one that was freed is given out first. The list goes before chunks
//   that were never used. Nothing else in a free chunk is written.
// * The size changes only while the segment is empty. A segment that belongs to nobody is zeroed: it has no chunks, so any free is
//   invalid.
// * Every free is verified: there must be a chunk at this address and the request must lead to the size of the segment. The rest is up
//   to the allocation shadow, see alloc_shadow.hpp.
// * asan: chunks that are not given out are poisoned except for the link, it has to be readable for the owner and for threads that free.
//   A chunk that was never used is poisoned completely. Poisoning is local to a process: another one may have freed the chunk, so whoever
//   accesses the link unpoisons it first.
//
// Two steps of a free are separate, so that a chunk can be kept somewhere else than in its segment, which considers it to be in use:
//     allocate = take + begin_use         deallocate = end_use + put
// See pool_allocator.hpp, it keeps chunks in lists of its own.
//
// Threads: everything is called by the owner thread. Other threads read shared_range and use the fields for retirement, see
// segment_retire.hpp. Every free of another thread reads the range and writes to the word, so they are far from each other.

#include <type_traits>

#include "cuw4/base/conf.hpp"
#include "cuw4/base/list.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/core/alloc_shadow.hpp"
#include "cuw4/core/pool_size.hpp"
#include "cuw4/core/retire_reclaim.hpp"

namespace cuw4 {
    // Link between chunks that are not in use, it may be written over an object of the program of any type. Marks of retired chunks are
    // removed, see segment_retire.hpp.
    void* load_chunk_link(const void* chunk);
    void store_chunk_link(void* chunk, void* next);

    // The memory is given to the program: a record in the allocation shadow of `memory` if there is one, poisoning.
    void begin_chunk_use(void* memory, AllocRecord* records, void* chunk, uint64 size);

    // Chunks of a segment. Does not change while the segment is in use.
    struct SegmentRange {
        // Number of the chunk at this address, the address must be inside of the segment. If no chunk begins there the number is not less
        // than `end`.
        uint32 number(const void* ptr) const;

        void* chunk(uint32 number) const;

        // The memory is given to the program. The size is the one that was requested.
        void begin_use(void* chunk, uint64 size) const;
        // Verifies a free and takes the memory away from the program, any thread. It must be called before the chunk is given back in any
        // way. Chunks starting with number `bound` were never used, a thread that does not know it passes `end`.
        void end_use(void* chunk, uint64 size, PoolSize pool_size, uint32 bound) const;

        void* memory{};         // the beginning of the segment
        AllocRecord* records{}; // its part of the allocation shadow, nullptr if diagnostics are off
        uint32 first{};
        uint32 end{};
        uint32 inverse{};       // of the odd factor of the size, 1 or 3, modulo 2^32
        uint8 shift{};          // of the size
        PoolSize size{};
    };

    struct alignas(conf_cacheline_pair) SegmentChunkPool {
        // Volatile, used by the owner thread only. It has its own copy of the range as in FastArena.
        ListEntry list_entry{}; // for whoever keeps the segment
        void* free{};           // list of chunks
        uint32 top{};
        uint32 num_used{};
        SegmentRange range{};

        // Immutable, read by all threads.
        alignas(conf_cacheline) SegmentRange shared_range{};

        // Written by all threads.
        alignas(conf_cacheline_pair) RetireReclaimPtr retired{}; // atomic, see RetiredChunkList
        SegmentChunkPool* next_retired{}; // belongs to whoever retires or reclaims the segment, protected by the retired flag
    };

    static_assert(sizeof(SegmentChunkPool) == conf_segment_handle_size && std::is_trivially_copyable_v<SegmentChunkPool>);

    struct SegmentChunkPoolConfig {
        void* memory{};    // the whole segment, aligned to the alignment of a chunk
        Memory shadow{};   // for the whole segment, empty if diagnostics are off
        PoolSize size{};
        uint32 first{};    // chunks [first, end) can be used, there is at least one
        uint32 end{};
    };

    struct ChunkList {
        void* head{};
        uint32 count{};
    };

    struct SegmentChunkPoolView {
        // Falsy view if the config is invalid. Everything that was in the handle is lost.
        static SegmentChunkPoolView create(Memory handle, const SegmentChunkPoolConfig& config);

        // nullptr if the segment is full. The size is the one that was requested, it is not greater than the size of a chunk.
        [[nodiscard]] void* allocate(uint64 size);
        // pool_size is what the request leads to, see PoolConfig::find
        void deallocate(void* chunk, uint64 size, PoolSize pool_size);

        // nullptr if the segment is full, the content of the chunk must not be accessed yet
        [[nodiscard]] void* take();
        void put(void* chunk);
        // All free chunks that were used before if there are at most max_count of them, this takes no walk through them. Otherwise the first
        // `portion` of them. If there are none, one chunk that was never used: until it is given out a free of it has to be found.
        // Empty if the segment is full. Links may have marks, the last one is nullptr without them.
        [[nodiscard]] ChunkList take_list(uint32 max_count, uint32 portion);
        // A list that is already linked. There is nothing after the tail, whatever its link is.
        void put_list(void* head, void* tail, uint32 count);

        // Everything that is in use is given back at once, wherever it is. The segment is as good as new.
        void reset();

        void begin_use(void* chunk, uint64 size) const {
            segment->range.begin_use(chunk, size);
        }

        void end_use(void* chunk, uint64 size, PoolSize pool_size) const {
            segment->range.end_use(chunk, size, pool_size, segment->top);
        }

        uint32 num_used() const {
            return segment->num_used;
        }

        // false if the segment belongs to nobody
        bool in_use() const {
            return segment->range.memory;
        }

        // number of all chunks
        uint32 capacity() const {
            return segment->range.end - segment->range.first;
        }

        // all chunks are in use
        bool full() const {
            return segment->num_used == capacity();
        }

        // nothing is in use
        bool empty() const {
            return segment->num_used == 0;
        }

        PoolSize size() const {
            return segment->range.size;
        }

        void* memory() const {
            return segment->range.memory;
        }

        explicit operator bool() const {
            return segment;
        }

        SegmentChunkPool* segment{};
    };
}

#include "cuw4/core/segment_chunk_pool.impl.hpp"
