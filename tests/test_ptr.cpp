#include "cuw4/base/ptr.hpp"

#include <type_traits>

#include "common/checks.hpp"

using namespace cuw4;

namespace {
    struct Object {
        uint64 first{};
        uint32 second{};
    };
}

TEST(Ptr, AdvanceAndSubtract) {
    uint64 array[4]{};
    EXPECT_EQ(advance_ptr(array, 8), &array[1]);
    EXPECT_EQ(advance_ptr(&array[3], -16), &array[1]);
    EXPECT_EQ(subptr(&array[3], &array[1]), 16);
    EXPECT_EQ(subptr(&array[1], &array[3]), -16);

    const uint64* const_array = array;
    static_assert(std::is_same_v<decltype(advance_ptr(const_array, 8)), const void*>);
    EXPECT_EQ(advance_ptr(const_array, 8), &array[1]);
}

TEST(Ptr, FieldToObject) {
    Object object;
    EXPECT_EQ(cuw4_field_to_obj(&object.first, Object, first), &object);
    EXPECT_EQ(cuw4_field_to_obj(&object.second, Object, second), &object);
    EXPECT_EQ(cuw4_field_to_obj((uint32*)nullptr, Object, second), nullptr);
}

TEST(Ptr, PackedPtr) {
    using Packed = PackedPtr<6>;
    static_assert(sizeof(Packed) == 8 && std::is_trivially_copyable_v<Packed>);

    alignas(64) Object object;
    for (uint64 data = 0; data < 64; data++) {
        Packed packed = Packed::packed(&object, data);
        EXPECT_EQ(packed.ptr<Object>(), &object);
        EXPECT_EQ(packed.data(), data);
    }

    EXPECT_EQ(Packed{}.ptr(), nullptr);
    EXPECT_EQ(Packed{}.data(), 0u);
    EXPECT_EQ(Packed::packed(nullptr, 5).ptr(), nullptr);
    EXPECT_EQ(Packed::packed(nullptr, 5).data(), 5u);
}

TEST(PtrDeathTest, InvalidArguments) {
    alignas(64) char memory[64]{};
    EXPECT_ASSERT((void)advance_ptr((void*)nullptr, 8), "null pointer");
    EXPECT_ASSERT((void)PackedPtr<6>::packed(memory + 32, 0), "pointer is not aligned");
    EXPECT_ASSERT((void)PackedPtr<6>::packed(memory, 64), "data does not fit");
}
