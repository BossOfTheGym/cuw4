#pragma once

// Which arenas are used first when the current one cannot serve a request. The order turns the size of a chunk, i.e. its region, into
// the group of the arena, stores do the rest: see arena_store.hpp.

#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    enum class ChunkOrder : uint32 { None, SmallFirst, BigFirst };

    // regions of the rca that provides the chunks
    constexpr uint32 num_arena_groups(ChunkOrder order, uint32 num_regions) {
        return order == ChunkOrder::None ? 1 : num_regions;
    }

    // chunks of a region with a greater index are bigger
    constexpr uint32 arena_group(ChunkOrder order, uint32 region, uint32 num_regions) {
        switch (order) {
            case ChunkOrder::None: break;
            case ChunkOrder::SmallFirst: return region;
            case ChunkOrder::BigFirst: return num_regions - 1 - region;
        }
        return 0;
    }
}
