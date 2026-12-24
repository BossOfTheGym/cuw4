#pragma once

// The first field of every chunk handle: a pointer to a chunk is enough to find its owner and the type of the handle.
//
// Threads: the header is written before the chunk is published, that is before a pointer into the chunk leaves the thread
// that creates the handle. After that it does not change while the chunk is live. Whoever got a pointer from another thread
// has already synchronized with the write, so reads are not atomic. An owner that changes would need atomic accesses.

#include <bit>
#include <type_traits>

#include "cuw4/base/conf.hpp"
#include "cuw4/base/ptr.hpp"

namespace cuw4 {
    struct ChunkHeader {
        static constexpr uint64 type_bits = std::countr_zero(conf_owner_alignment);
        static constexpr uint64 num_types = conf_owner_alignment;

        // owner must be aligned to conf_owner_alignment, type must be less than num_types
        static ChunkHeader create(const void* owner, uint32 type) {
            return {PackedPtr<type_bits>::packed(owner, type)};
        }

        template<class T = void>
        T* owner() const {
            return packed.ptr<T>();
        }

        uint32 type() const {
            return (uint32)packed.data();
        }

        PackedPtr<type_bits> packed{};
    };

    static_assert(sizeof(ChunkHeader) == 8 && std::is_trivially_copyable_v<ChunkHeader>);
}
