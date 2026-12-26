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
//
// Retire slots: chunks that other threads free are collected in one of several lists. A chunk always goes to the same one, neighbouring chunks
// go to different ones: they are often allocated one after another and freed by different threads at the same time.
//
// Threads: everything is called by the owner thread. Other threads read shared_range and use the slots, see segment_retire.hpp. Every free
// reads the range, so it does not share a cacheline with anything that changes.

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

    // What is retired to the segment pool is a slot and not the whole segment. It knows nothing about its segment, the address is enough.
    struct alignas(conf_cacheline_pair) RetireSlot {
        RetireReclaimPtr retired{}; // atomic, see RetiredChunkList
        RetireSlot* next_retired{}; // belongs to whoever retires or reclaims the slot, protected by the retired flag
    };

    struct alignas(conf_cacheline_pair) SegmentChunkPool {
        // Volatile, used by the owner thread only. It has its own copy of the range as in FastArena.
        ListEntry list_entry{}; // for whoever keeps the segment
        void* free{};           // list of chunks
        uint32 top{};
        uint32 num_used{};
        SegmentRange range{};

        // Used by all threads. The range is immutable.
        alignas(conf_cacheline) SegmentRange shared_range{};
        RetireSlot slots[conf_retire_slots]{};
    };

    static_assert(sizeof(SegmentChunkPool) == conf_segment_handle_size && std::is_trivially_copyable_v<SegmentChunkPool>);

    struct SegmentChunkPoolConfig {
        void* memory{};    // the whole segment, aligned to the alignment of a chunk
        Memory shadow{};   // for the whole segment, empty if diagnostics are off
        PoolSize size{};
        uint32 first{};    // chunks [first, end) can be used, there is at least one
        uint32 end{};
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
        // A list that is already linked. There is nothing after the tail, whatever its link is.
        void put_list(void* head, void* tail, uint32 count);

        void begin_use(void* chunk, uint64 size) const {
            segment->range.begin_use(chunk, size);
        }

        void end_use(void* chunk, uint64 size, PoolSize pool_size) const {
            segment->range.end_use(chunk, size, pool_size, segment->top);
        }

        RetireSlot* slot(uint32 number) const {
            return &segment->slots[number % conf_retire_slots];
        }

        uint32 num_used() const {
            return segment->num_used;
        }

        // all chunks are in use
        bool full() const {
            return segment->num_used == segment->range.end - segment->range.first;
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
