#pragma once

// Relaxed counters for statistics. They do not synchronize anything.
// * counter_*         only one thread modifies the counter, any thread may read it atomically. No locked instructions.
// * shared_counter_*  any thread modifies the counter. Must not run concurrently with counter_* on the same counter:
//                     updates would be lost.
// * copy_counters     may run concurrently with all of the above. Every field is a value the counter really had, but the
//                     fields are read one by one, so relations between them (allocated >= freed) are not guaranteed.
// * reset_counters    a modification like counter_*, sets every field to zero.

#include <array>
#include <atomic>
#include <bit>
#include <type_traits>

#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    inline void counter_add(uint64& counter, uint64 amount) {
        std::atomic_ref ref{counter};
        ref.store(ref.load(std::memory_order_relaxed) + amount, std::memory_order_relaxed);
    }

    inline void counter_sub(uint64& counter, uint64 amount) {
        std::atomic_ref ref{counter};
        ref.store(ref.load(std::memory_order_relaxed) - amount, std::memory_order_relaxed);
    }

    inline void shared_counter_add(uint64& counter, uint64 amount) {
        std::atomic_ref{counter}.fetch_add(amount, std::memory_order_relaxed);
    }

    inline void shared_counter_sub(uint64& counter, uint64 amount) {
        std::atomic_ref{counter}.fetch_sub(amount, std::memory_order_relaxed);
    }

    // T consists of uint64 fields only, nested structs and arrays of them are allowed
    template<class T>
    concept CounterStruct = std::is_trivially_copyable_v<T> && std::has_unique_object_representations_v<T>
        && alignof(T) == alignof(uint64) && sizeof(T) % sizeof(uint64) == 0;

    template<CounterStruct T>
    T copy_counters(const T& counters) {
        std::array<uint64, sizeof(T) / sizeof(uint64)> copy;
        // atomic_ref does not accept const objects in C++20, nothing is written
        auto* fields = (uint64*)&counters;
        for (uint64 i = 0; i < copy.size(); i++) {
            copy[i] = std::atomic_ref{fields[i]}.load(std::memory_order_relaxed);
        }
        return std::bit_cast<T>(copy);
    }

    template<CounterStruct T>
    void reset_counters(T& counters) {
        auto* fields = (uint64*)&counters;
        for (uint64 i = 0; i < sizeof(T) / sizeof(uint64); i++) {
            std::atomic_ref{fields[i]}.store(0, std::memory_order_relaxed);
        }
    }
}
