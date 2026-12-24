#pragma once

#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    template<uint64 bit_capacity>
    struct Bitmap {
        static_assert(bit_capacity > 0);

        static constexpr uint64 word_size = 64;
        static constexpr uint64 num_words = (bit_capacity + word_size - 1) / word_size;
        static constexpr uint64 null_bit = bit_capacity;

        void set(uint64 bit);
        void unset(uint64 bit);
        bool get(uint64 bit) const;

        // the first set bit that is not less than start, null_bit if there is none
        uint64 get_first_set(uint64 start = 0) const;

        uint64 words[num_words]{};
    };
}

#include "cuw4/base/bitmap.impl.hpp"
