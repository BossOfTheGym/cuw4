#pragma once

// Diagnostics of an rca: tracks who owns every chunk. Detects a chunk that is given to two owners, released twice or released
// by somebody else. All checks are critical.
//
// The owner is set after the chunk is allocated and reset before it is deallocated. Owners are only compared, never
// dereferenced.
//
// Threads: everything may be called by any thread. Everything is relaxed: shadow does not synchronize anything, atomic operations
// make sure that only one of several conflicting owners succeeds.

#include "cuw4/base/memory.hpp"

namespace cuw4 {
    struct ChunkShadowView {
        // Memory is an array of zeroed pointers, one per handle.
        static ChunkShadowView create(Memory memory);

        // owner must not be nullptr
        void set_owner(uint32 handle, const void* owner);
        void reset_owner(uint32 handle, const void* owner);
        // nullptr if there is none
        const void* owner(uint32 handle) const;

        explicit operator bool() const {
            return owners;
        }

        const void** owners{}; // atomic
        uint64 num_handles{};
    };
}

#include "cuw4/core/chunk_shadow.impl.hpp"
