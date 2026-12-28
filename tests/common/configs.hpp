#pragma once

#include <ostream>

#include "cuw4/base/typedefs.hpp"

// Configs for tests of the whole library. Heaps are small: whatever goes wrong, a process cannot take more than 200 MiB, and it is
// the shared heap or a chain of at most several private ones. Threads fight for the last chunks, this is one more thing to test.
struct TestConfig {
    const char* name;
    const char* text;
    cuw4::uint64 cutoff = 1 << 14;
    bool retain = false; // of the main rca
    bool segments = true; // pools and arenas in segments
};

inline void PrintTo(const TestConfig& config, std::ostream* out) {
    *out << config.name;
}

// 16 MiB
#define CUW4_TEST_SMALL_HUGE \
    "[rca_huge]\n" \
    "enabled = on\n" \
    "page_size_log2 = 21\n" \
    "region_size_log2 = 23\n" \
    "min_chunk_size_log2 = 21\n" \
    "max_chunk_size_log2 = 22\n"

#define CUW4_TEST_FREQUENT_RECLAIM \
    "[reclaim]\n" \
    "retired_period = 1\n" \
    "dead_period = 1\n" \
    "max_arenas_per_reclaim = 1\n"

#define CUW4_TEST_DIAGNOSTICS \
    "[diagnostics]\n" \
    "alloc_shadow = on\n" \
    "chunk_shadow = on\n"

inline constexpr TestConfig test_configs[] = {
    // chunks of 2 ... 16 MiB, there are few of them, 128 MiB
    {
        "BigChunks",
        "[rca]\n"
        "region_size_log2 = 25\n"
        "max_chunk_size_log2 = 24\n"
        "splits_log2 = 1\n",
    },
    {
        "Shared",
        "[allocator]\nheap_sharing = shared\n"
        "[rca]\n"
        "region_size_log2 = 25\n"
        "max_chunk_size_log2 = 24\n"
        "splits_log2 = 0\n"
        CUW4_TEST_SMALL_HUGE,
    },
    // chunks of 16 KiB ... 2 MiB, rare paths are frequent, 160 MiB
    {
        "SmallChunks",
        "[allocator]\n"
        "size_cutoff_log2 = 5\n"
        "max_alignment_log2 = 14\n"
        "cache_size_log2 = 16\n"
        "max_cached_chunk_size_log2 = 15\n"
        "[rca]\n"
        "region_size_log2 = 24\n"
        "min_chunk_size_log2 = 14\n"
        "max_chunk_size_log2 = 21\n"
        "splits_log2 = 3\n"
        "[pool]\n"
        "max_size_log2 = 12\n"
        "segment_size_log2 = 14\n"
        "[segment_arena]\n"
        "max_size_log2 = 12\n"
        "segment_size_log2 = 14\n"
        CUW4_TEST_SMALL_HUGE CUW4_TEST_FREQUENT_RECLAIM,
        1 << 5,
    },
    // the cutoff and the maximum alignment are equal to the smallest chunk, chunks are never decommitted or cached,
    // pools and arenas in segments have sizes above their default limits, a segment is the smallest chunk
    {
        "RetainNoCache",
        "[allocator]\n"
        "size_cutoff_log2 = 21\n"
        "max_alignment_log2 = 21\n"
        "cache_size_log2 = 0\n"
        "[rca]\n"
        "region_size_log2 = 25\n"
        "max_chunk_size_log2 = 24\n"
        "splits_log2 = 0\n"
        "retain = on\n"
        "[pool]\n"
        "max_size_log2 = 17\n"
        "segment_size_log2 = 21\n"
        "[segment_arena]\n"
        "max_size_log2 = 17\n"
        "segment_size_log2 = 21\n"
        CUW4_TEST_SMALL_HUGE,
        1 << 21,
        true,
    },
    // all splits, both shadows, a segment of a pool is the smallest chunk
    {
        "Diagnostics",
        "[allocator]\n"
        "size_cutoff_log2 = 10\n"
        "[rca]\n"
        "region_size_log2 = 25\n"
        "min_chunk_size_log2 = 18\n"
        "max_chunk_size_log2 = 21\n"
        "splits_log2 = 4\n"
        "[pool]\n"
        "max_size_log2 = 15\n"
        "segment_size_log2 = 18\n"
        CUW4_TEST_SMALL_HUGE CUW4_TEST_FREQUENT_RECLAIM CUW4_TEST_DIAGNOSTICS,
        1 << 10,
    },
    {
        "SharedDiagnostics",
        "[allocator]\nheap_sharing = shared\n"
        "[rca]\n"
        "region_size_log2 = 25\n"
        "max_chunk_size_log2 = 23\n"
        "splits_log2 = 2\n"
        "retain = on\n"
        CUW4_TEST_SMALL_HUGE CUW4_TEST_DIAGNOSTICS,
        1 << 14,
        true,
    },
    // everything is in usual arenas
    {
        "NoSegments",
        "[allocator]\n"
        "size_cutoff_log2 = 10\n"
        "[rca]\n"
        "region_size_log2 = 25\n"
        "min_chunk_size_log2 = 18\n"
        "max_chunk_size_log2 = 21\n"
        "splits_log2 = 2\n"
        "[pool]\n"
        "max_size_log2 = 0\n"
        "[segment_arena]\n"
        "max_size_log2 = 0\n"
        CUW4_TEST_SMALL_HUGE CUW4_TEST_FREQUENT_RECLAIM CUW4_TEST_DIAGNOSTICS,
        1 << 10,
        false,
        false,
    },
};
