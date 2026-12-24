#pragma once

#include "cuw4/base/bits.hpp"
#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    // Raw memory which objects are created in.
    struct Memory {
        template<class T>
        static Memory from(T* object) {
            return {object, sizeof(T)};
        }

        static Memory from(void* ptr, uint64 size) {
            return {ptr, size};
        }

        template<class T>
        bool fits() const {
            return fits(sizeof(T), alignof(T));
        }

        bool fits(uint64 required_size, uint64 alignment) const {
            return ptr && size >= required_size && is_aligned(ptr, alignment);
        }

        explicit operator bool() const {
            return ptr;
        }

        void* ptr{};
        uint64 size{};
    };
}
