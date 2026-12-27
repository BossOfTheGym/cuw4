#pragma once

// Random work through the public api with verification of everything that is seen from outside: content of the memory, alignment,
// overlaps, statistics. For jobs in fresh processes, see fresh_process.hpp: a failure ends the process from any thread.

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <new>
#include <random>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

#include "common/api.hpp"
#include "common/processes.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/arena_segments.hpp"
#include "cuw4/core/fast_arena.hpp"

// JOB_CHECK for any thread and any function
#define JOB_REQUIRE(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
            _exit(1); \
        } \
    } while (0)

// Stress tests take several seconds. CUW4_TEST_SCALE=100 makes them run about 100 times longer.
inline cuw4::uint64 test_scale() {
    static const cuw4::uint64 scale = [] {
        const char* text = getenv("CUW4_TEST_SCALE");
        cuw4::uint64 value = text ? strtoull(text, nullptr, 10) : 1;
        return value ? value : 1;
    }();
    return scale;
}

// Kills the process if it hangs. Not inherited by children.
inline void start_watchdog() {
    alarm((unsigned)(120 * test_scale()));
}

using Random = std::minstd_rand;

struct Allocation {
    using AllocFunction = void* (*)(uint64_t, uint64_t);

    static constexpr AllocFunction functions[] = {cuw4_alloc, cuw4_alloc_short_term, cuw4_alloc_long_term, cuw4_alloc_huge};

    // Falsy if there is no memory. The api is selected by the category, CUW4_NUM_CATEGORIES means handles.
    static Allocation create(cuw4::uint32 api, cuw4::uint64 size, cuw4::uint64 alignment, cuw4::uint32 pattern) {
        Allocation allocation{.size = size, .alignment = alignment, .api = api, .pattern = pattern};
        if (api == CUW4_NUM_CATEGORIES) {
            allocation.ptr = cuw4_alloc_handle(size, alignment).ptr;
        } else {
            allocation.ptr = functions[api](size, alignment);
        }
        if (allocation.ptr) {
            JOB_REQUIRE(cuw4::is_aligned((cuw4::uintptr)allocation.ptr, std::max(alignment, cuw4_min_alignment())));
            allocation.for_samples_([&](cuw4::uint8* data, cuw4::uint64 length) { std::memset(data, (int)pattern, length); });
        }
        return allocation;
    }

    void check() const {
        // asan does not know about the memory allocated by other processes
        cuw4::unpoison_memory(ptr, size);
        for_samples_([&](const cuw4::uint8* data, cuw4::uint64 length) {
            for (cuw4::uint64 i = 0; i < length; i++) {
                JOB_REQUIRE(data[i] == (cuw4::uint8)pattern);
            }
        });
    }

    void destroy() {
        check();
        if (api == CUW4_NUM_CATEGORIES) {
            cuw4_free_handle({.ptr = ptr, .size = size, .alignment_log2 = cuw4::intlog2(alignment), .reserved = 0});
        } else {
            cuw4_free(ptr, size, alignment);
        }
        ptr = nullptr;
    }

    explicit operator bool() const {
        return ptr;
    }

    // Small allocations are used completely, of others only the edges and some places in the middle.
    template<class Function>
    void for_samples_(Function&& function) const {
        constexpr cuw4::uint64 edge = 1024;
        constexpr cuw4::uint64 num_samples = 16;
        auto* data = (cuw4::uint8*)ptr;
        if (size <= 2 * edge) {
            function(data, size);
            return;
        }
        function(data, edge);
        function(data + size - edge, edge);
        for (cuw4::uint64 i = 1; i < num_samples; i++) {
            function(data + size / num_samples * i, 1);
        }
    }

    void* ptr{};
    cuw4::uint64 size{};
    cuw4::uint64 alignment{};
    cuw4::uint32 api{};
    cuw4::uint32 pattern{};
};

// Every allocation has its own memory. The vector is reordered.
inline void require_no_overlaps(std::vector<Allocation>& allocations) {
    std::sort(allocations.begin(), allocations.end(), [](const Allocation& a, const Allocation& b) { return a.ptr < b.ptr; });
    for (size_t i = 1; i < allocations.size(); i++) {
        const Allocation& previous = allocations[i - 1];
        JOB_REQUIRE((char*)previous.ptr + std::max<cuw4::uint64>(previous.size, 1) <= allocations[i].ptr);
    }
}

// Random requests: all magnitudes are equally probable, limits and the cutoff are frequent.
struct RequestSource {
    explicit RequestSource(cuw4::uint64 seed, cuw4::uint64 size_limit = ~cuw4::uint64{}, cuw4::uint64 cutoff = 1 << 14)
        : random{seed * 7919 + 1}, cutoff{cutoff}, huge_enabled{cuw4_max_alloc_size_huge() != 0} {
        max_size = std::min<cuw4::uint64>(cuw4_max_alloc_size(), size_limit);
        max_size_huge = std::min<cuw4::uint64>(cuw4_max_alloc_size_huge(), size_limit);
        max_alignment = cuw4_max_alignment();
    }

    cuw4::uint64 any_value(cuw4::uint64 max) {
        // sizes near the borders are the most interesting ones
        switch (random() % 64) {
            case 0: return max;
            case 1: return max - 1;
            case 2: return std::min(cutoff, max);
            case 3: return std::min(cutoff + 1, max);
            case 4: return 0;
            default: break;
        }
        cuw4::uint64 magnitude = random() % (cuw4::intlog2(max) + 1);
        return std::min(cuw4::intpow2(magnitude) + random() % cuw4::intpow2(magnitude), max);
    }

    Allocation allocate() {
        cuw4::uint32 api = random() % 16 ? random() % 3 : (cuw4::uint32)CUW4_NUM_CATEGORIES;
        if (huge_enabled && random() % 16 == 0) {
            api = CUW4_CATEGORY_HUGE;
        }
        cuw4::uint64 size = any_value(api == CUW4_CATEGORY_HUGE ? max_size_huge : max_size);
        cuw4::uint64 alignment = random() % 2 ? 16 : cuw4::intpow2(random() % (cuw4::intlog2(max_alignment) + 1));
        return Allocation::create(api, size, alignment, random());
    }

    Random random;
    cuw4::uint64 cutoff{};
    cuw4::uint64 max_size{};
    cuw4::uint64 max_size_huge{};
    cuw4::uint64 max_alignment{};
    bool huge_enabled{};
};

// Allocations of all threads and processes, any of them may free any one.
struct LiveTable {
    static constexpr cuw4::uint32 empty = 0;
    static constexpr cuw4::uint32 full = 1; // anything else is the id of the process that has locked the slot

    struct Slot {
        cuw4::uint32 state{}; // atomic, the rest belongs to whoever has locked the slot
        Allocation allocation{};
    };

    static constexpr cuw4::uint32 num_slots = 512;

    // in memory that is shared with children regardless of the config
    static LiveTable* create() {
        void* memory = mmap(nullptr, sizeof(LiveTable), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        JOB_REQUIRE(memory != MAP_FAILED);
        return new (memory) LiveTable{};
    }

    // Frees what is in a random slot or allocates if it is empty. Returns false if there is no memory. For memory of the second rca
    // this is not a failure: tests give it only several chunks.
    bool random_operation(RequestSource& source) {
        Slot& slot = slots[source.random() % num_slots];
        std::atomic_ref state{slot.state};
        cuw4::uint32 old_state = state.load(std::memory_order_relaxed);
        if (old_state > full || !state.compare_exchange_strong(old_state, (cuw4::uint32)getpid(), std::memory_order_acquire)) {
            return true;
        }
        if (old_state == full) {
            slot.allocation.destroy();
            state.store(empty, std::memory_order_release);
            return true;
        }
        slot.allocation = source.allocate();
        bool allocated = (bool)slot.allocation;
        bool failed = !allocated && slot.allocation.api != CUW4_CATEGORY_HUGE;
        state.store(allocated ? full : empty, std::memory_order_release);
        return !failed;
    }

    // Forgets allocations that a killed process was working with, returns their number.
    cuw4::uint32 forget(pid_t process) {
        cuw4::uint32 num_forgotten = 0;
        for (Slot& slot : slots) {
            auto expected = (cuw4::uint32)process;
            num_forgotten += std::atomic_ref{slot.state}.compare_exchange_strong(expected, empty, std::memory_order_acquire);
        }
        return num_forgotten;
    }

    // Frees everything when nobody else uses the table.
    void drain() {
        std::vector<Allocation> allocations;
        for (Slot& slot : slots) {
            cuw4::uint32 state = std::atomic_ref{slot.state}.exchange(empty, std::memory_order_acquire);
            JOB_REQUIRE(state <= full);
            if (state == full) {
                allocations.push_back(slot.allocation);
            }
        }
        require_no_overlaps(allocations);
        for (Allocation& allocation : allocations) {
            allocation.destroy();
        }
    }

    Slot slots[num_slots]{};
    cuw4::uint32 stop{}; // atomic, tells other processes to finish
};

inline cuw4::uint64 used_chunks(const cuw4_allocator_stats_t& stats) {
    return used_chunks(stats.rca) + used_chunks(stats.rca_huge);
}

// A test of pools or of arenas in segments must not pass because its config turns them off. The calling thread must have nothing in use.

// Only a pool gives out a single chunk again while its neighbour lives.
inline bool pools_are_used() {
    void* neighbours[] = {cuw4_alloc(100, 16), cuw4_alloc(100, 16), cuw4_alloc(100, 16)};
    cuw4_free(neighbours[1], 100, 16);
    void* again = cuw4_alloc(100, 16);
    const bool reused = again && again == neighbours[1];
    for (void* ptr : {neighbours[0], again, neighbours[2]}) {
        cuw4_free(ptr, 100, 16);
    }
    return reused;
}

// The first allocation of an arena in a segment is right behind the handle, the one of a usual arena is at the beginning of a chunk.
inline bool segment_arenas_are_used() {
    void* first = cuw4_alloc_short_term(100, 16);
    cuw4_free(first, 100, 16);
    return first && cuw4::modpow2((cuw4::uintptr)first, cuw4::min_arena_segment_size_log2) == sizeof(cuw4::FastArena);
}

// All memory is freed, all other threads are dead: everything must be in the rca.
inline void require_everything_returned(bool retain = false) {
    cleanup_all((cuw4::uint32)(allocator_stats().tlas_free + allocator_stats().tlas_dead + allocator_stats().tlas_dying + 32));
    cuw4_reclaim();

    cuw4_thread_stats_t thread = thread_stats();
    JOB_REQUIRE(thread.cached_chunks.count == 0 && thread.cached_chunks.bytes == 0 && thread.postponed_arenas == 0);
    cuw4_allocator_stats_t stats = allocator_stats();
    JOB_REQUIRE(stats.tlas_alive <= 1 && stats.tlas_dying == 0 && stats.tlas_dead == 0 && stats.tlas_corrupted == 0);
    for (const cuw4_amount& chunks : stats.chunks) {
        JOB_REQUIRE(chunks.count == 0 && chunks.bytes == 0);
    }
    JOB_REQUIRE(stats.cached_chunks.count == 0 && stats.cached_chunks.bytes == 0);
    JOB_REQUIRE(used_chunks(stats) == 0);
    for (const cuw4_region_stats& region : stats.rca.regions) {
        JOB_REQUIRE(retain ? region.committed <= region.total : region.committed == 0);
    }
}
