#pragma once

// Integer math on powers of two. Operations on two integers are done in their common type,
// so mulpow2(uint32, uint64) does not overflow 32 bits.

#include <bit>
#include <type_traits>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    template<Integer T>
    constexpr uint64 bitsize() {
        return sizeof(T) * 8;
    }

    template<Integer T>
    constexpr bool is_pow2(T value) {
        return std::has_single_bit((std::make_unsigned_t<T>)value);
    }

    // rounds down
    template<Integer T>
    constexpr T intlog2(T value) {
        CUW4_ASSERT(value > 0, "logarithm of a non-positive value");
        // not bit_width - 1: gcc makes one instruction of this and five of that
        return (T)((uint64)std::countl_zero((std::make_unsigned_t<T>)value) ^ (bitsize<T>() - 1));
    }

    template<Integer T>
    constexpr T intpow2(T value_log2) {
        CUW4_ASSERT((uint64)value_log2 < bitsize<T>(), "shift is too big");
        return (T)((T)1 << value_log2);
    }

    template<Integer T, Integer U>
    constexpr auto mulpow2(T value, U factor_log2) {
        using C = std::common_type_t<T, U>;
        CUW4_ASSERT((uint64)factor_log2 < bitsize<C>(), "shift is too big");
        return (C)((C)value << factor_log2);
    }

    template<Integer T, Integer U>
    constexpr auto divpow2(T value, U divisor_log2) {
        using C = std::common_type_t<T, U>;
        CUW4_ASSERT((uint64)divisor_log2 < bitsize<C>(), "shift is too big");
        return (C)((C)value >> divisor_log2);
    }

    template<Integer T, Integer U>
    constexpr auto modpow2(T value, U divisor_log2) {
        using C = std::common_type_t<T, U>;
        CUW4_ASSERT((uint64)divisor_log2 < bitsize<C>(), "shift is too big");
        return (C)((C)value & (((C)1 << divisor_log2) - 1));
    }

    template<Integer T>
    constexpr bool is_alignment(T value) {
        return is_pow2(value);
    }

    template<Integer T, Integer U>
    constexpr bool is_aligned(T value, U alignment) {
        CUW4_ASSERT(is_alignment(alignment), "not an alignment");
        return !(value & (alignment - 1));
    }

    template<Integer U>
    inline bool is_aligned(const void* ptr, U alignment) {
        return is_aligned((uintptr)ptr, alignment);
    }

    // rounds down
    template<Integer T, Integer U>
    constexpr auto align_down(T value, U alignment) {
        using C = std::common_type_t<T, U>;
        CUW4_ASSERT(is_alignment(alignment), "not an alignment");
        return (C)((C)value & ~((C)alignment - 1));
    }

    // Rounds up. It is up to the caller to make sure that the result is representable.
    template<Integer T, Integer U>
    constexpr auto align(T value, U alignment) {
        using C = std::common_type_t<T, U>;
        return align_down((C)((C)value + (C)alignment - 1), alignment);
    }

    // bits [first, last) are set
    template<UnsignedInteger T>
    constexpr T bitmask(uint64 first, uint64 last) {
        CUW4_ASSERT(first < last && last <= bitsize<T>(), "invalid range of bits");
        constexpr T all = (T)~T{};
        return (T)((T)(all << first) & (T)(all >> (bitsize<T>() - last)));
    }
}
