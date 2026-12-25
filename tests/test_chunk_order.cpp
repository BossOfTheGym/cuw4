#include "cuw4/alloc/chunk_order.hpp"

#include <gtest/gtest.h>

using namespace cuw4;

TEST(ChunkOrder, None) {
    EXPECT_EQ(num_arena_groups(ChunkOrder::None, 8), 1u);
    for (uint32 region = 0; region < 8; region++) {
        EXPECT_EQ(arena_group(ChunkOrder::None, region, 8), 0u);
    }
}

TEST(ChunkOrder, PreferredChunksHaveLesserGroups) {
    for (uint32 num_regions : {1u, 6u, 8u}) {
        EXPECT_EQ(num_arena_groups(ChunkOrder::SmallFirst, num_regions), num_regions);
        EXPECT_EQ(num_arena_groups(ChunkOrder::BigFirst, num_regions), num_regions);
        for (uint32 region = 0; region < num_regions; region++) {
            EXPECT_EQ(arena_group(ChunkOrder::SmallFirst, region, num_regions), region);
            EXPECT_EQ(arena_group(ChunkOrder::BigFirst, region, num_regions), num_regions - 1 - region);
        }
    }
}
