#pragma once

// Requests of the benchmarks and what the program does with its memory. Nothing here knows about allocators.

#include <algorithm>
#include <bit>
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
        // the alignment is not greater than the size, as for arrays of vectors, cachelines and pages
        bool natural_alignment{};
        // the size is rounded up to the alignment, as sizeof in C++
        bool whole_size{};
        // distance between written bytes: 64 is every cacheline, 4096 is every page
        uint32_t touch_stride{64};

        double mean_size() const {
            return min_size == max_size ? min_size : (max_size - min_size) / std::log((double)max_size / min_size);
        }
    };

    struct Request {
        uint32_t size{};
        uint32_t alignment{};
    };

    struct Object {
        void* ptr{};
        Request request{};
    };

    inline Request random_request(const Memory& memory, Random& random) {
        double real_size = memory.min_size * std::pow((double)memory.max_size / memory.min_size, random.unit());
        uint32_t size = std::clamp((uint32_t)real_size, memory.min_size, memory.max_size);
        uint32_t max_alignment_log2 = memory.max_alignment_log2;
        if (memory.natural_alignment) {
            max_alignment_log2 = std::clamp((uint32_t)std::bit_width(size) - 1, memory.min_alignment_log2, max_alignment_log2);
        }
        uint32_t num_alignments = max_alignment_log2 - memory.min_alignment_log2 + 1;
        uint32_t alignment = 1u << (memory.min_alignment_log2 + random.below(num_alignments));
        if (memory.whole_size) {
            size = (size + alignment - 1) & -alignment;
        }
        return {.size = size, .alignment = alignment};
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
