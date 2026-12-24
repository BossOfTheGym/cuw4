#include "cuw4/base/bits.hpp"

#include <type_traits>

#include "common/checks.hpp"

using namespace cuw4;

static_assert(is_pow2(1) && is_pow2(64u) && is_pow2(uint64{1} << 63));
static_assert(!is_pow2(0) && !is_pow2(3) && !is_pow2(~uint64{0}));

static_assert(intlog2(1) == 0 && intlog2(2) == 1 && intlog2(3) == 1 && intlog2(4) == 2);
static_assert(intlog2(~uint64{0}) == 63);
static_assert(intpow2(uint64{0}) == 1 && intpow2(uint64{63}) == uint64{1} << 63);

// operations are done in the common type: the narrow argument does not truncate the result
static_assert(mulpow2(uint32{5000}, uint64{21}) == uint64{5000} << 21);
static_assert(mulpow2(uint64{3}, uint32{40}) == uint64{3} << 40);
static_assert(std::is_same_v<decltype(mulpow2(uint32{}, uint64{})), uint64>);
static_assert(divpow2(~uint64{0}, uint32{40}) == (uint64{1} << 24) - 1);
static_assert(modpow2(~uint64{0}, uint32{40}) == (uint64{1} << 40) - 1);
static_assert(modpow2(~uint64{0}, uint8{63}) == ~uint64{0} >> 1);
static_assert(modpow2(uint64{0x1234}, 0) == 0);

static_assert(is_aligned(0, 16) && is_aligned(uint64{1} << 40, uint32{4096}));
static_assert(!is_aligned(8, 16) && !is_aligned((uint64{1} << 40) + 1, uint32{4096}));

static_assert(align(0, 16) == 0 && align(1, 16) == 16 && align(16, 16) == 16 && align(17, 16) == 32);
static_assert(align_down(15, 16) == 0 && align_down(16, 16) == 16 && align_down(31, 16) == 16);
static_assert(align(0xFFFF'FFFF'0000'0001ull, uint16{4096}) == 0xFFFF'FFFF'0000'1000ull);
static_assert(align_down(0xFFFF'FFFF'0000'1FFFull, uint8{128}) == 0xFFFF'FFFF'0000'1F80ull);
static_assert(std::is_same_v<decltype(align(uint32{}, uint64{})), uint64>);

static_assert(bitmask<uint64>(0, 64) == ~uint64{0});
static_assert(bitmask<uint64>(0, 1) == 1 && bitmask<uint64>(63, 64) == uint64{1} << 63);
static_assert(bitmask<uint32>(4, 8) == 0xF0);
static_assert(bitmask<uint8>(1, 7) == 0x7E);

TEST(Bits, PointerAlignment) {
    alignas(64) char memory[64]{};
    EXPECT_TRUE(is_aligned(memory, 64));
    EXPECT_TRUE(is_aligned(memory + 16, 16));
    EXPECT_FALSE(is_aligned(memory + 16, 32));
}

TEST(BitsDeathTest, InvalidArguments) {
    volatile uint64 zero = 0;
    volatile uint64 width = 64;
    volatile int negative = -1;
    EXPECT_ASSERT((void)intlog2((uint64)zero), "logarithm");
    EXPECT_ASSERT((void)intpow2((uint64)width), "shift is too big");
    EXPECT_ASSERT((void)mulpow2(uint64{1}, (uint64)width), "shift is too big");
    EXPECT_ASSERT((void)divpow2(uint64{1}, (uint64)width), "shift is too big");
    EXPECT_ASSERT((void)modpow2(uint64{1}, (uint64)width), "shift is too big");
    EXPECT_ASSERT((void)modpow2(1, (int)negative), "shift is too big");
    EXPECT_ASSERT((void)is_aligned(uint64{1}, (uint64)zero), "not an alignment");
    EXPECT_ASSERT((void)align(uint64{1}, width - 1), "not an alignment");
    EXPECT_ASSERT((void)bitmask<uint64>(width, 64), "invalid range of bits");
    EXPECT_ASSERT((void)bitmask<uint64>(0, width + 1), "invalid range of bits");
}
