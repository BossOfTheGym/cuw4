#include "cuw4/core/chunk_shadow.hpp"

#include <vector>

#include "common/checks.hpp"

using namespace cuw4;

namespace {
    struct ChunkShadowTest : testing::Test {
        std::vector<void*> memory = std::vector<void*>(4);
        ChunkShadowView shadow = ChunkShadowView::create(Memory::from(memory.data(), memory.size() * sizeof(void*)));
        int first{};
        int second{};
    };

    using ChunkShadowDeathTest = ChunkShadowTest;
}

TEST_F(ChunkShadowTest, InvalidMemory) {
    testing::internal::CaptureStderr();
    EXPECT_FALSE(ChunkShadowView::create({}));
    EXPECT_FALSE(ChunkShadowView::create({memory.data(), 7}));
    EXPECT_FALSE(ChunkShadowView::create({(char*)memory.data() + 1, 16}));
    testing::internal::GetCapturedStderr();
}

TEST_F(ChunkShadowTest, OwnerIsTracked) {
    ASSERT_TRUE(shadow);
    EXPECT_EQ(shadow.num_handles, 4u);
    for (uint32 handle = 0; handle < 4; handle++) {
        EXPECT_EQ(shadow.owner(handle), nullptr);
    }
    shadow.set_owner(0, &first);
    shadow.set_owner(3, &second);
    EXPECT_EQ(shadow.owner(0), &first);
    EXPECT_EQ(shadow.owner(1), nullptr);
    EXPECT_EQ(shadow.owner(3), &second);
    shadow.reset_owner(0, &first);
    EXPECT_EQ(shadow.owner(0), nullptr);
    shadow.set_owner(0, &second);
    EXPECT_EQ(shadow.owner(0), &second);
}

TEST_F(ChunkShadowDeathTest, Conflicts) {
    shadow.set_owner(1, &first);
    EXPECT_DEATH(shadow.set_owner(1, &second), "chunk already has an owner");
    EXPECT_DEATH(shadow.set_owner(1, &first), "chunk already has an owner");
    EXPECT_DEATH(shadow.reset_owner(1, &second), "chunk belongs to another owner");
    EXPECT_DEATH(shadow.reset_owner(0, &first), "chunk belongs to another owner");
    shadow.reset_owner(1, &first);
    EXPECT_DEATH(shadow.reset_owner(1, &first), "chunk belongs to another owner");
}

TEST_F(ChunkShadowDeathTest, InvalidArguments) {
    EXPECT_DEATH(shadow.set_owner(4, &first), "invalid handle");
    EXPECT_DEATH(shadow.reset_owner(4, &first), "invalid handle");
    EXPECT_DEATH(shadow.owner(4), "invalid handle");
    EXPECT_DEATH(shadow.set_owner(0, nullptr), "chunk must have an owner");
    EXPECT_DEATH(shadow.reset_owner(0, nullptr), "chunk must have an owner");
}
