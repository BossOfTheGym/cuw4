#pragma once

// Requests of the benchmarks and what the program does with its memory. Nothing here knows about allocators.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "adapters.hpp"
#include "support.hpp"

namespace bench {
    // splitmix64, the sequence depends only on the seed
    struct Random {
        uint64_t next() {
            uint64_t x = state += 0x9e3779b97f4a7c15;
            x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9;
            x = (x ^ (x >> 27)) * 0x94d049bb133111eb;
            return x ^ (x >> 31);
        }

        uint64_t below(uint64_t bound) { return next() % bound; }
        double unit() { return (double)(next() >> 11) * 0x1p-53; }

        uint64_t state{};
    };

    // Distribution of requests and the way the memory is used.
    struct Memory {
        // log-uniform: every power of two is equally probable, small sizes are more frequent as in real programs
        uint32_t min_size{};
        uint32_t max_size{};
        // every power of two of the range is equally probable
        uint32_t min_alignment_log2{4};
        uint32_t max_alignment_log2{4};
        // distance between written bytes: 64 is every cacheline, 4096 is every page
        uint32_t touch_stride{64};

        double mean_size() const {
            return min_size == max_size ? min_size : (max_size - min_size) / std::log((double)max_size / min_size);
        }
    };

    inline constexpr Memory tiny{.min_size = 16, .max_size = 64};
    inline constexpr Memory small{.min_size = 16, .max_size = 1024};
    inline constexpr Memory moderate{.min_size = 1 << 10, .max_size = 16 << 10};
    inline constexpr Memory medium{.min_size = 16 << 10, .max_size = 256 << 10, .touch_stride = 4096};
    inline constexpr Memory mixed{.min_size = 16, .max_size = 256 << 10, .touch_stride = 4096};

    // Known lifetimes: one allocation of `long_period` lives long, others replace a random object of a small set and die soon.
    inline constexpr uint32_t long_period = 64;
    inline constexpr uint32_t num_short_lived = 1024;

    struct Request {
        uint32_t size{};
        uint32_t alignment{};
    };

    struct Object {
        void* ptr{};
        Request request{};
    };

    inline Request random_request(const Memory& memory, Random& random) {
        double size = memory.min_size * std::pow((double)memory.max_size / memory.min_size, random.unit());
        uint32_t num_alignments = memory.max_alignment_log2 - memory.min_alignment_log2 + 1;
        return {
            .size = std::clamp((uint32_t)size, memory.min_size, memory.max_size),
            .alignment = 1u << (memory.min_alignment_log2 + random.below(num_alignments)),
        };
    }

    // Allocates and writes to every cacheline or page of the object. The first word is checked when the object is freed.
    inline Object create_object(const Adapter& adapter, Request request, uint32_t stride, Lifetime lifetime = Lifetime::Unknown) {
        void* ptr = adapter.allocate[(uint32_t)lifetime](request.size, request.alignment);
        if (!ptr) [[unlikely]] {
            fail("allocation of %u bytes aligned to %u has failed", request.size, request.alignment);
        }
        if ((uintptr_t)ptr & (request.alignment - 1)) [[unlikely]] {
            fail("allocation of %u bytes is not aligned to %u", request.size, request.alignment);
        }
        for (uint64_t i = stride; i < request.size; i += stride) {
            ((char*)ptr)[i] = 1;
        }
        ((char*)ptr)[request.size - 1] = 1;
        memcpy(ptr, &ptr, sizeof(ptr));
        return {ptr, request};
    }

    inline void destroy_object(const Adapter& adapter, const Object& object) {
        void* content;
        memcpy(&content, object.ptr, sizeof(content));
        if (content != object.ptr) [[unlikely]] {
            fail("content of %u bytes aligned to %u has changed", object.request.size, object.request.alignment);
        }
        adapter.deallocate(object.ptr, object.request.size, object.request.alignment);
    }
}
