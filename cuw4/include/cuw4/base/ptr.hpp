#pragma once

#include <cstddef>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    // offsets are in bytes, that is why only void pointers are returned
    inline void* advance_ptr(void* ptr, ptrdiff offset) {
        CUW4_ASSERT(ptr, "null pointer");
        return (char*)ptr + offset;
    }

    inline const void* advance_ptr(const void* ptr, ptrdiff offset) {
        CUW4_ASSERT(ptr, "null pointer");
        return (const char*)ptr + offset;
    }

    // a - b in bytes
    inline ptrdiff subptr(const void* a, const void* b) {
        return (const char*)a - (const char*)b;
    }

    // nullptr is allowed and gives nullptr
    template<class Object>
    Object* field_to_obj(void* field, uint64 field_offset) {
        return field ? (Object*)advance_ptr(field, -(ptrdiff)field_offset) : nullptr;
    }

    // Pointer aligned to 2^bits with data in its low bits.
    template<uint64 bits>
    struct PackedPtr {
        static constexpr uint64 data_mask = bitmask<uint64>(0, bits);

        static PackedPtr packed(const void* ptr, uint64 data) {
            CUW4_ASSERT(!((uint64)ptr & data_mask), "pointer is not aligned");
            CUW4_ASSERT(!(data & ~data_mask), "data does not fit");
            return {(uint64)ptr | data};
        }

        template<class T = void>
        T* ptr() const {
            return (T*)(raw & ~data_mask);
        }

        uint64 data() const {
            return raw & data_mask;
        }

        uint64 raw{};
    };
}

#define cuw4_field_to_obj(field_ptr, Object, field_name) \
    ::cuw4::field_to_obj<Object>((field_ptr), offsetof(Object, field_name))
