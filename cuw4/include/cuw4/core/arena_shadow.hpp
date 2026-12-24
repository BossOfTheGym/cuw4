#pragma once

// Diagnostics of an arena: a record per allocation, detects frees that do not match any allocation.
//
// Records are kept in ascending address order, so a free is a binary search. A record is never removed, only marked as free.
// When there is no place for a new record the arena must not allocate anymore.
// After reset old allocations are forgotten: a late double free is an invalid free, unless the same address is in use again.
//
// Threads:
// * create, record_alloc, full and reset are called by the owner thread of the arena only;
// * record_free is called by any thread, also concurrently with record_alloc.
//   It must happen before the memory is given back to the arena, so before the reset that follows.
//
// Memory orders: a search goes through records of allocations that this thread knows nothing about. The count is published with
// release and read with acquire, so all records below it are visible. Records are accessed atomically to make concurrent
// double frees distinguishable: exactly one of them succeeds. Everything else is synchronized by whoever passes pointers between
// threads and by retire-reclaim, so records are relaxed.

#include "cuw4/base/conf.hpp"
#include "cuw4/base/memory.hpp"

namespace cuw4 {
    struct ArenaShadowEntry {
        uint64 rel_addr : 31;
        uint64 size : 31;
        uint64 in_use : 1;
        uint64 reserved : 1;
    };

    static_assert(sizeof(ArenaShadowEntry) == 8);
    static_assert(conf_max_chunk_size_log2 < 31, "size of an allocation must fit into a record");

    // The header is followed by the records.
    struct ArenaShadow {
        ArenaShadowEntry* entries() { // atomic
            return (ArenaShadowEntry*)(this + 1);
        }

        uint64 count{};    // atomic, written by the owner
        uint64 capacity{}; // immutable
    };

    enum class ArenaShadowStatus : uint32 {
        Ok,
        InvalidFree,  // there is no such allocation
        SizeMismatch, // allocated with another size, the record is not changed
        DoubleFree,
    };

    struct ArenaShadowView {
        // Takes the whole memory, it must have place for at least one record. Content of the memory does not matter.
        static ArenaShadowView create(Memory memory);

        // must not be full, rel_addr must be greater than the previous one
        void record_alloc(uint64 rel_addr, uint64 size);
        // size is the one that was passed to record_alloc
        [[nodiscard]] ArenaShadowStatus record_free(uint64 rel_addr, uint64 size);

        bool full() const;
        void reset();

        explicit operator bool() const {
            return shadow;
        }

        ArenaShadow* shadow{};
    };
}

#include "cuw4/core/arena_shadow.impl.hpp"
