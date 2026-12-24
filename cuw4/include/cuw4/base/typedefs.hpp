#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>

namespace cuw4 {
    using uint = unsigned;

    using uint8 = std::uint8_t;
    using uint16 = std::uint16_t;
    using uint32 = std::uint32_t;
    using uint64 = std::uint64_t;

    using int8 = std::int8_t;
    using int16 = std::int16_t;
    using int32 = std::int32_t;
    using int64 = std::int64_t;

    using uintptr = std::uintptr_t;
    using ptrdiff = std::ptrdiff_t;

    static_assert(sizeof(void*) == sizeof(uint64), "only 64-bit platforms are supported");

    template<class T>
    concept Integer = std::integral<T>;

    template<class T>
    concept UnsignedInteger = std::unsigned_integral<T>;
}
