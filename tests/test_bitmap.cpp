#include "cuw4/base/bitmap.hpp"

#include <bitset>
#include <random>

#include "common/checks.hpp"

using namespace cuw4;

template<class BitmapType>
struct BitmapTest : testing::Test {
    static constexpr uint64 capacity = BitmapType::null_bit;

    static uint64 first_set(const std::bitset<capacity>& model, uint64 start) {
        while (start < capacity && !model[start]) {
            start++;
        }
        return start;
    }

    void expect_equal(const std::bitset<capacity>& model) {
        for (uint64 bit = 0; bit < capacity; bit++) {
            ASSERT_EQ(bitmap.get(bit), model[bit]) << bit;
            ASSERT_EQ(bitmap.get_first_set(bit), first_set(model, bit)) << bit;
        }
    }

    BitmapType bitmap;
};

// one word, exact words, partial last word
using BitmapTypes = testing::Types<Bitmap<1>, Bitmap<63>, Bitmap<64>, Bitmap<65>, Bitmap<121>, Bitmap<128>, Bitmap<300>>;
TYPED_TEST_SUITE(BitmapTest, BitmapTypes);

TYPED_TEST(BitmapTest, Empty) {
    this->expect_equal({});
}

TYPED_TEST(BitmapTest, SingleBit) {
    for (uint64 bit = 0; bit < this->capacity; bit++) {
        std::bitset<TestFixture::capacity> model;
        this->bitmap.set(bit);
        model.set(bit);
        this->expect_equal(model);
        this->bitmap.unset(bit);
    }
    this->expect_equal({});
}

TYPED_TEST(BitmapTest, RandomOperations) {
    std::minstd_rand random{42};
    std::bitset<TestFixture::capacity> model;
    for (uint i = 0; i < 1000; i++) {
        uint64 bit = random() % this->capacity;
        if (random() % 2) {
            this->bitmap.set(bit);
            model.set(bit);
        } else {
            this->bitmap.unset(bit);
            model.reset(bit);
        }
        this->expect_equal(model);
    }
}

TEST(BitmapDeathTest, InvalidBit) {
    Bitmap<65> bitmap;
    EXPECT_ASSERT(bitmap.set(65), "invalid bit");
    EXPECT_ASSERT(bitmap.unset(65), "invalid bit");
    EXPECT_ASSERT((void)bitmap.get(65), "invalid bit");
    EXPECT_ASSERT((void)bitmap.get_first_set(65), "invalid bit");
}
