#pragma once

// Diagnostics of allocations: a table with a record for every conf_min_alignment bytes of a chunk. Detects frees that do not match any
// allocation and memory that is given out twice. All checks are critical.
//
//     record of an allocation = records[(ptr - memory) / conf_min_alignment]      exact size, state
//
// * It does not matter who divides the chunk and how: the place of a record follows from the address alone.
// * The table is never reset. Whoever uses the chunk may start over, divide it in another way or pass it to somebody else, but only when
//   nothing in it is in use. So no old record can be taken for a live allocation, only the message may be inexact: a free of an address
//   that is not an allocation anymore is reported as a double free.
// * So the table must be zeroed before its first use, afterwards it goes together with the chunk.
//
// Threads:
// * record_alloc is called by the owner of the memory, before the pointer is given to anybody else.
// * record_free is called by any thread. It must happen before the memory is given back in any way: added to a counter of freed bytes,
//   pushed to a list, retired. Until then the allocation counts as used, so neither the chunk nor the table can disappear, and the
//   address cannot be allocated again.
//
// Memory orders: everything is relaxed. An alloc is seen by the free because the pointer is passed with synchronization, a free is seen
// by the next alloc of the same address because the memory is given back with synchronization. Correct threads never compete for a record.
// The exchange is for the incorrect ones: exactly one of several simultaneous frees succeeds.

#include "cuw4/base/conf.hpp"
#include "cuw4/base/memory.hpp"

namespace cuw4 {
    enum class AllocState : uint32 {
        NeverUsed, // zeroed memory
        Freed,
        InUse,
    };

    struct alignas(uint64) AllocRecord {
        bool operator==(const AllocRecord&) const = default;

        uint32 size{}; // the one that was passed to allocate
        AllocState state{};
    };

    static_assert(sizeof(AllocRecord) == 8);
    static_assert(conf_max_chunk_size_log2 < 32, "size of an allocation must fit into a record");

    // size of the table, memory_size is a multiple of conf_min_alignment
    constexpr uint64 alloc_shadow_size(uint64 memory_size) {
        return memory_size / conf_min_alignment * sizeof(AllocRecord);
    }

    struct AllocShadowView {
        // Falsy view if the table is too small. The content of the table is not changed.
        static AllocShadowView create(Memory memory, Memory table);

        // It is up to the caller to check that ptr is aligned to conf_min_alignment and that the allocation is inside of the memory.
        void record_alloc(const void* ptr, uint64 size);
        // size is the one that was passed to record_alloc
        void record_free(const void* ptr, uint64 size);

        explicit operator bool() const {
            return records;
        }

        AllocRecord& record_(const void* ptr) const;
        // marks the memory as freed, returns the previous record
        AllocRecord exchange_free_(const void* ptr, uint64 size);

        const void* memory{};
        AllocRecord* records{}; // atomic
    };
}

#include "cuw4/core/alloc_shadow.impl.hpp"
