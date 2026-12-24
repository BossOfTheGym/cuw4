#include "cuw4/core/chunk_header.hpp"

#include "common/checks.hpp"

using namespace cuw4;

TEST(ChunkHeader, KeepsOwnerAndType) {
    alignas(conf_owner_alignment) char owner[conf_owner_alignment];
    for (uint32 type = 0; type < ChunkHeader::num_types; type++) {
        ChunkHeader header = ChunkHeader::create(owner, type);
        EXPECT_EQ(header.owner<char>(), owner);
        EXPECT_EQ(header.type(), type);
    }
    EXPECT_EQ(ChunkHeader{}.owner(), nullptr);
    EXPECT_EQ(ChunkHeader{}.type(), 0u);
}

TEST(ChunkHeaderDeathTest, InvalidArguments) {
    alignas(conf_owner_alignment) char owner[conf_owner_alignment];
    EXPECT_ASSERT((void)ChunkHeader::create(owner + conf_owner_alignment / 2, 0), "pointer is not aligned");
    EXPECT_ASSERT((void)ChunkHeader::create(owner, ChunkHeader::num_types), "data does not fit");
}
