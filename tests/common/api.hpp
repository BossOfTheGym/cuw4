#pragma once

#include <cstring>

#include "cuw4/base/typedefs.hpp"
#include "cuw4/cuw4.hpp"

inline cuw4_thread_stats_t thread_stats() {
    cuw4_thread_stats_t stats;
    cuw4_thread_stats(&stats);
    return stats;
}

inline cuw4_allocator_stats_t allocator_stats() {
    cuw4_allocator_stats_t stats;
    cuw4_allocator_stats(&stats);
    return stats;
}

inline cuw4::uint64 used_chunks(const cuw4_rca_stats& rca) {
    cuw4::uint64 used = 0;
    for (const cuw4_region_stats& region : rca.regions) {
        used += region.used;
    }
    return used;
}

// Enough to visit every slot several times.
inline void cleanup_all(cuw4::uint32 num_threads = 64) {
    for (cuw4::uint32 i = 0; i < 4 * num_threads; i++) {
        cuw4_cleanup();
    }
}

// Allocation filled with a pattern.
struct Block {
    static Block create(cuw4::uint64 size, int pattern) {
        Block block{cuw4_alloc(size, 16), size, pattern};
        if (block.ptr) {
            std::memset(block.ptr, pattern, size);
        }
        return block;
    }

    bool valid() const {
        for (cuw4::uint64 i = 0; i < size; i++) {
            if (!ptr || ((const unsigned char*)ptr)[i] != (unsigned char)pattern) {
                return false;
            }
        }
        return true;
    }

    // returns false if the content was damaged
    bool destroy() {
        bool was_valid = valid();
        cuw4_free(ptr, size, 16);
        ptr = nullptr;
        return was_valid;
    }

    void* ptr{};
    cuw4::uint64 size{};
    int pattern{};
};
