#pragma once

#include <bit>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/bitmap.hpp"
#include "cuw4/base/bits.hpp"

namespace cuw4 {
    template<uint64 bit_capacity>
    void Bitmap<bit_capacity>::set(uint64 bit) {
        CUW4_ASSERT(bit < bit_capacity, "invalid bit");
        words[bit / word_size] |= intpow2(bit % word_size);
    }

    template<uint64 bit_capacity>
    void Bitmap<bit_capacity>::unset(uint64 bit) {
        CUW4_ASSERT(bit < bit_capacity, "invalid bit");
        words[bit / word_size] &= ~intpow2(bit % word_size);
    }

    template<uint64 bit_capacity>
    bool Bitmap<bit_capacity>::get(uint64 bit) const {
        CUW4_ASSERT(bit < bit_capacity, "invalid bit");
        return words[bit / word_size] & intpow2(bit % word_size);
    }

    template<uint64 bit_capacity>
    uint64 Bitmap<bit_capacity>::get_first_set(uint64 start) const {
        CUW4_ASSERT(start < bit_capacity, "invalid bit");
        uint64 index = start / word_size;
        uint64 word = words[index] & bitmask<uint64>(start % word_size, word_size);
        while (!word) {
            if (++index == num_words) {
                return null_bit;
            }
            word = words[index];
        }
        return index * word_size + std::countr_zero(word);
    }
}
