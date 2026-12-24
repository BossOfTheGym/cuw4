#include "cuw4/base/memory.hpp"

#include <gtest/gtest.h>

using namespace cuw4;

namespace {
    struct alignas(32) Object {
        char data[32];
    };
}

TEST(Memory, From) {
    Object object;
    Memory memory = Memory::from(&object);
    EXPECT_EQ(memory.ptr, &object);
    EXPECT_EQ(memory.size, sizeof(Object));
    EXPECT_TRUE(memory.fits<Object>());

    memory = Memory::from(&object, 16);
    EXPECT_EQ(memory.ptr, &object);
    EXPECT_EQ(memory.size, 16u);
}

TEST(Memory, FitsType) {
    alignas(32) char buffer[64];
    EXPECT_TRUE(Memory::from(buffer, 32).fits<Object>());
    EXPECT_FALSE(Memory::from(buffer, 31).fits<Object>());
    EXPECT_FALSE(Memory::from(buffer + 16, 48).fits<Object>());
}

TEST(Memory, FitsSizeAndAlignment) {
    alignas(32) char buffer[64];
    EXPECT_TRUE(Memory::from(buffer, 64).fits(64, 32));
    EXPECT_FALSE(Memory::from(buffer, 64).fits(65, 32));
    EXPECT_FALSE(Memory::from(buffer + 16, 16).fits(16, 32));
    EXPECT_TRUE(Memory::from(buffer + 16, 16).fits(16, 16));
}

TEST(Memory, Empty) {
    EXPECT_FALSE(Memory{});
    EXPECT_FALSE(Memory{}.fits(0, 1));
    EXPECT_FALSE(Memory::from(nullptr, 64).fits<Object>());
}
