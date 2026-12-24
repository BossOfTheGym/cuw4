#include "cuw4/base/acquired.hpp"

#include "common/checks.hpp"

using namespace cuw4;

namespace {
    struct Resource {
        int id{};
    };
}

TEST(Acquired, Value) {
    Acquired<Resource> acquired = Resource{42};
    ASSERT_TRUE(acquired);
    EXPECT_FALSE(acquired.is_none());
    EXPECT_FALSE(acquired.is_invalid());
    EXPECT_EQ((*acquired).id, 42);
    EXPECT_EQ(acquired->id, 42);
}

TEST(Acquired, Pointer) {
    Resource resource;
    Acquired<Resource*> acquired = &resource;
    ASSERT_TRUE(acquired);
    EXPECT_EQ(*acquired, &resource);
}

TEST(Acquired, ReasonOfAbsence) {
    auto none = Acquired<Resource>::none();
    EXPECT_FALSE(none);
    EXPECT_TRUE(none.is_none());
    EXPECT_FALSE(none.is_invalid());

    auto invalid = Acquired<Resource>::invalid();
    EXPECT_FALSE(invalid);
    EXPECT_TRUE(invalid.is_invalid());
    EXPECT_FALSE(invalid.is_none());
}

TEST(AcquiredDeathTest, AccessToAbsentValue) {
    EXPECT_ASSERT((void)*Acquired<Resource>::none(), "nothing is acquired");
    EXPECT_ASSERT((void)Acquired<Resource>::invalid()->id, "nothing is acquired");
}
