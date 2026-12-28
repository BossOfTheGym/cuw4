// Basic operations of the public interface.

#include "cuw4/cuw4.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "common/api.hpp"
#include "common/fresh_process.hpp"
#include "common/threads.hpp"
#include "cuw4/alloc/options.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/sys/huge_pages.hpp"

using namespace cuw4;

namespace {
    using AllocFunction = void* (*)(uint64_t, uint64_t);

    constexpr AllocFunction alloc_functions[] = {cuw4_alloc, cuw4_alloc_short_term, cuw4_alloc_long_term, cuw4_alloc_huge};

    // The second rca has exactly one chunk.
    constexpr const char* huge_config =
        "[rca_huge]\n"
        "enabled = on\n"
        "page_size_log2 = 12\n"
        "region_size_log2 = 22\n"
        "min_chunk_size_log2 = 22\n"
        "max_chunk_size_log2 = 22\n";

    constexpr const char* diagnostics_config =
        "[diagnostics]\n"
        "alloc_shadow = on\n"
        "chunk_shadow = on\n";

    // everything is in usual arenas
    constexpr const char* no_segments_config =
        "[pool]\n"
        "max_size_log2 = 0\n"
        "[segment_arena]\n"
        "max_size_log2 = 0\n";
}

TEST(Api, AnySizeAndAlignment) {
    struct Allocation {
        void* ptr;
        uint64 size;
        uint64 alignment;
        int pattern;
    };
    std::vector<Allocation> allocations;
    int pattern = 0;
    for (AllocFunction alloc : {cuw4_alloc, cuw4_alloc_short_term, cuw4_alloc_long_term}) {
        for (uint64 size : {1, 32, 33, 100, 4096, 16384, 16385, 100000, 5000000}) {
            for (uint64 alignment = 1; alignment <= cuw4_max_alignment(); alignment *= 2) {
                void* ptr = alloc(size, alignment);
                ASSERT_NE(ptr, nullptr);
                ASSERT_TRUE(is_aligned((uintptr)ptr, alignment < 32 ? 32 : alignment));
                std::memset(ptr, ++pattern, size);
                allocations.push_back({ptr, size, alignment, pattern});
            }
        }
    }
    for (const Allocation& allocation : allocations) {
        auto* data = (const uint8*)allocation.ptr;
        ASSERT_EQ(data[0], (uint8)allocation.pattern);
        ASSERT_EQ(std::memcmp(data, data + 1, allocation.size - 1), 0);
        cuw4_free(allocation.ptr, allocation.size, allocation.alignment);
    }
}

TEST(Api, Limits) {
    EXPECT_EQ(cuw4_min_alloc_size(), 32u);
    EXPECT_EQ(cuw4_min_alignment(), 32u);
    const AllocatorOptions options;
    EXPECT_EQ(cuw4_max_alignment(), intpow2(options.allocator.max_alignment_log2));
    EXPECT_EQ(cuw4_max_alloc_size(), intpow2(options.rca.max_chunk_size_log2));
    EXPECT_EQ(cuw4_max_alloc_size_huge(), options.rca_huge.enabled ? intpow2(options.rca_huge.config.max_chunk_size_log2) : 0);

    void* ptr = cuw4_alloc(cuw4_max_alloc_size(), cuw4_max_alignment());
    ASSERT_NE(ptr, nullptr);
    ((char*)ptr)[cuw4_max_alloc_size() - 1] = 1;
    cuw4_free(ptr, cuw4_max_alloc_size(), cuw4_max_alignment());
}

TEST(Api, RequestsOutOfLimits) {
    EXPECT_EQ(cuw4_alloc(cuw4_max_alloc_size() + 1, 16), nullptr);
    EXPECT_EQ(cuw4_alloc(~uint64{}, 16), nullptr);
    EXPECT_EQ(cuw4_alloc(16, cuw4_max_alignment() * 2), nullptr);
    // the segment exists and has a place
    for (uint64 size : {1, 100, 1000, 4096}) {
        void* ptr = cuw4_alloc(size, 16);
        ASSERT_NE(ptr, nullptr);
        for (uint64 alignment : {0, 3, 17, 33, 48, 96, 4095}) {
            EXPECT_EQ(cuw4_alloc(size, alignment), nullptr) << size << " " << alignment;
            EXPECT_EQ(cuw4_alloc_short_term(size, alignment), nullptr) << size << " " << alignment;
            EXPECT_EQ(cuw4_alloc_long_term(size, alignment), nullptr) << size << " " << alignment;
        }
        cuw4_free(ptr, size, 16);
    }
    // segments have place for such sizes, but the alignment is not allowed
    for (uint64 alignment = cuw4_max_alignment() * 2; alignment; alignment *= 2) {
        for (uint64 size : {0, 1, 100, 8192, 20000}) {
            EXPECT_EQ(cuw4_alloc(size, alignment), nullptr) << size << " " << alignment;
            EXPECT_EQ(cuw4_alloc_short_term(size, alignment), nullptr) << size << " " << alignment;
        }
    }
    for (uint64 size : {~uint64{} - 31, ~uint64{} - 4096, uint64{1} << 63}) {
        for (uint64 alignment : {uint64{1}, uint64{32}, cuw4_max_alignment()}) {
            EXPECT_EQ(cuw4_alloc(size, alignment), nullptr) << size << " " << alignment;
            EXPECT_EQ(cuw4_alloc_short_term(size, alignment), nullptr) << size << " " << alignment;
        }
    }
    EXPECT_EQ(cuw4_alloc(16, 0), nullptr);
    EXPECT_EQ(cuw4_alloc(16, 48), nullptr);
    EXPECT_EQ(cuw4_alloc_huge(cuw4_max_alloc_size_huge() + 1, 16), nullptr);
}

TEST(Api, NullAndZero) {
    cuw4_free(nullptr, 100, 16);
    cuw4_free_handle({});
    void* first = cuw4_alloc(0, 16);
    void* second = cuw4_alloc(0, 16);
    ASSERT_TRUE(first && second);
    EXPECT_NE(first, second);
    cuw4_free(first, 0, 16);
    cuw4_free(second, 0, 16);
}

TEST(Api, Handle) {
    static_assert(sizeof(cuw4_handle) == 16);
    cuw4_handle handle = cuw4_alloc_handle(100000, 1024);
    ASSERT_NE(handle.ptr, nullptr);
    EXPECT_TRUE(is_aligned((uintptr)handle.ptr, 1024));

    // ptr:64, size:48, alignment_log2:8, reserved:8
    uint64 words[2];
    std::memcpy(words, &handle, sizeof(handle));
    EXPECT_EQ(words[0], (uintptr)handle.ptr);
    EXPECT_EQ(words[1], 100000 | uint64{10} << 48);

    uint64 freed = thread_stats().freed.bytes;
    cuw4_free_handle(handle);
    // from a pool or from an arena, it depends on the limit of pools
    const PoolSize pool_size = AllocatorOptions{}.pool.find(100000, 1024);
    EXPECT_EQ(thread_stats().freed.bytes - freed, pool_size ? pool_size.size() : 100000);

    handle = cuw4_alloc_handle(cuw4_max_alloc_size() + 1, 16);
    std::memcpy(words, &handle, sizeof(handle));
    EXPECT_EQ(words[0], 0u);
    EXPECT_EQ(words[1], 0u);
}

TEST(Api, Batch) {
    for (uint64 size : {0, 1, 32, 100, 5000}) {
        for (uint64 alignment = 1; alignment <= cuw4_max_alignment(); alignment *= 4) {
            for (uint64 count : {1, 2, 100}) {
                const uint64 stride = align(std::max<uint64>(size, 1), std::max(alignment, cuw4_min_alignment()));
                cuw4_amount before = thread_stats().allocated;
                auto* batch = (char*)cuw4_alloc_batch(count, size, alignment);
                ASSERT_NE(batch, nullptr);
                ASSERT_TRUE(is_aligned((uintptr)batch, alignment < 32 ? 32 : alignment));
                cuw4_amount after = thread_stats().allocated;
                EXPECT_EQ(after.count - before.count, count);
                EXPECT_EQ(after.bytes - before.bytes, count * align(std::max<uint64>(size, 1), 32));
                for (uint64 i = 0; i < count; i++) {
                    std::memset(batch + i * stride, (int)i, size);
                }
                for (uint64 i = count; i-- > 0;) {
                    for (uint64 j = 0; j < size; j++) {
                        ASSERT_EQ(batch[i * stride + j], (char)i);
                    }
                    cuw4_free(batch + i * stride, size, alignment);
                }
            }
        }
    }
}

TEST(Api, BatchLimits) {
    const uint64 max_size = cuw4_max_alloc_size();
    EXPECT_EQ(cuw4_alloc_batch(0, 100, 16), nullptr);
    EXPECT_EQ(cuw4_alloc_batch(1, 100, 0), nullptr);
    EXPECT_EQ(cuw4_alloc_batch(1, 100, 48), nullptr);
    EXPECT_EQ(cuw4_alloc_batch(1, 100, cuw4_max_alignment() * 2), nullptr);
    EXPECT_EQ(cuw4_alloc_batch(1, max_size + 1, 16), nullptr);
    EXPECT_EQ(cuw4_alloc_batch(2, max_size, 16), nullptr);
    EXPECT_EQ(cuw4_alloc_batch(uint64{1} << 59, 32, 16), nullptr);
    EXPECT_EQ(cuw4_alloc_batch(~uint64{}, ~uint64{}, 16), nullptr);

    const uint64 size = 1 << 16;
    const uint64 count = max_size / size;
    EXPECT_EQ(cuw4_alloc_batch(count + 1, size, 16), nullptr);
    auto* batch = (char*)cuw4_alloc_batch(count, size, 16);
    ASSERT_NE(batch, nullptr);
    batch[max_size - 1] = 1;
    for (uint64 i = 0; i < count; i++) {
        cuw4_free(batch + i * size, size, 16);
    }
}

TEST(Api, HugePageSizes) {
    const HugePageSizes& expected = system_huge_page_sizes();
    uint64_t sizes[HugePageSizes::capacity]{};
    ASSERT_EQ(cuw4_huge_page_sizes(sizes, std::size(sizes)), expected.count);
    for (uint64 i = 0; i < expected.count; i++) {
        EXPECT_TRUE(expected.contains(sizes[i]));
    }
    uint64_t untouched = 77;
    EXPECT_EQ(cuw4_huge_page_sizes(&untouched, 0), expected.count);
    EXPECT_EQ(untouched, 77u);
}

TEST(Api, CategoriesHaveOwnChunks) {
    expect_fresh_success(huge_config, [] {
        JOB_CHECK(cuw4_max_alloc_size_huge() == 1 << 22);
        void* ptrs[CUW4_NUM_CATEGORIES];
        for (uint32 i = 0; i < CUW4_NUM_CATEGORIES; i++) {
            ptrs[i] = alloc_functions[i](1000, 16);
            JOB_CHECK(ptrs[i]);
            for (uint32 other = 0; other < CUW4_NUM_CATEGORIES; other++) {
                JOB_CHECK(thread_stats().chunks[other].count == (other <= i));
            }
        }
        for (void* ptr : ptrs) {
            cuw4_free(ptr, 1000, 16);
        }
        return true;
    });
}

// Counters have different values, so none of them can be confused with another one.
// Bytes are counted by what an allocation takes: the size of the pool or, in arenas, the size rounded up to the minimum alignment.
static void check_stats(const std::string& config, AllocFunction alloc, cuw4_category category, uint64 taken_by_300) {
    expect_fresh_success(config, [&] {
        cuw4_thread_stats_t empty = thread_stats();
        JOB_CHECK(empty.allocated.count == 0 && empty.chunks[0].count == 0);
        JOB_CHECK(allocator_stats().rca.num_regions == 0);

        void* ptrs[5];
        for (void*& ptr : ptrs) {
            ptr = alloc(100, 16);
        }
        void* large = cuw4_alloc_long_term(1 << 21, 16);
        void* huge = cuw4_alloc_huge(100, 16);
        JOB_CHECK(large && huge);
        cuw4_free(ptrs[0], 100, 16);
        cuw4_free(ptrs[1], 100, 16);
        cuw4_free(large, 1 << 21, 16);
        void* foreign = nullptr;
        std::thread{[&] {
            foreign = alloc(300, 16);
            cuw4_free(ptrs[2], 100, 16);
        }}.join();
        cuw4_free(foreign, 300, 16);
        cuw4_reclaim();

        cuw4_thread_stats_t stats = thread_stats();
        JOB_CHECK(stats.allocated.count == 7 && stats.allocated.bytes == 6 * 128 + (1 << 21));
        JOB_CHECK(stats.freed.count == 3 && stats.freed.bytes == 2 * 128 + (1 << 21));
        JOB_CHECK(stats.freed_remotely.count == 1 && stats.freed_remotely.bytes == taken_by_300);
        JOB_CHECK(stats.reclaimed.count == 1 && stats.reclaimed.bytes == 128);
        JOB_CHECK(stats.chunks[category].count == 1 && stats.chunks[category].bytes == 1 << 21);
        JOB_CHECK(stats.chunks[CUW4_CATEGORY_LONG_TERM].count == 0);
        JOB_CHECK(stats.chunks[CUW4_CATEGORY_HUGE].count == 1 && stats.chunks[CUW4_CATEGORY_HUGE].bytes == 1 << 22);
        JOB_CHECK(stats.cached_chunks.count == 0 && stats.postponed_arenas == 0);

        cuw4_allocator_stats_t all = allocator_stats();
        JOB_CHECK(all.rca.num_regions == 6 && all.rca_huge.num_regions == 1);
        JOB_CHECK(all.rca.regions[0].total == 1 << 15 && all.rca.regions[0].used == 2 && all.rca.regions[0].committed == 2);
        JOB_CHECK(all.rca_huge.regions[0].total == 1 && all.rca_huge.regions[0].used == 1);
        JOB_CHECK(all.chunks[category].count == 2 && all.chunks[CUW4_CATEGORY_HUGE].count == 1);
        JOB_CHECK(all.tlas_alive == 1 && all.tlas_dying + all.tlas_dead == 1 && all.tlas_free == 0 && all.tlas_corrupted == 0);
        JOB_CHECK(all.abandoned_frees == 0);

        // the memory of the dead thread is not in use anymore
        cuw4_cleanup();
        all = allocator_stats();
        JOB_CHECK(all.tlas_alive == 1 && all.tlas_free == 1 && all.chunks[category].count == 1);
        return true;
    });
}

TEST(Api, Stats) {
    check_stats(huge_config, cuw4_alloc, CUW4_CATEGORY_GENERAL, 384);
    check_stats(huge_config, cuw4_alloc_short_term, CUW4_CATEGORY_SHORT_TERM, 320);
}

TEST(Api, StatsWithoutSegments) {
    const std::string config = std::string{huge_config} + no_segments_config;
    check_stats(config, cuw4_alloc, CUW4_CATEGORY_GENERAL, 320);
    check_stats(config, cuw4_alloc_short_term, CUW4_CATEGORY_SHORT_TERM, 320);
}

TEST(Api, ReclaimReturnsMemory) {
    expect_fresh_success("", [] {
        cuw4_reclaim();
        cuw4_cleanup();
        JOB_CHECK(allocator_stats().tlas_alive == 0);

        void* ptr = cuw4_alloc(1 << 20, 16);
        cuw4_free(ptr, 1 << 20, 16);
        JOB_CHECK(used_chunks(allocator_stats().rca) == 1);
        cuw4_reclaim();
        JOB_CHECK(used_chunks(allocator_stats().rca) == 0);
        return true;
    });
}

TEST(Api, ConfigIsUsed) {
    constexpr const char* config =
        "[allocator]\n"
        "max_alignment_log2 = 14\n"
        "[rca]\n"
        "max_chunk_size_log2 = 22\n"
        "wrong_key = 1\n";
    expect_fresh_success(config, [] {
        JOB_CHECK(cuw4_max_alignment() == 1 << 14 && cuw4_max_alloc_size() == 1 << 22);
        void* ptr = cuw4_alloc(1 << 22, 1 << 14);
        JOB_CHECK(ptr && is_aligned((uintptr)ptr, 1 << 14));
        JOB_CHECK(!cuw4_alloc((1 << 22) + 1, 16) && !cuw4_alloc(16, 1 << 15));
        cuw4_free(ptr, 1 << 22, 1 << 14);
        return true;
    }, "unknown key");
}

TEST(Api, InvalidFree) {
    static char foreign[64];
    expect_fresh_death("", [] { cuw4_free(foreign, 16, 1); }, "invalid free");
    expect_fresh_death("", [] {
        (void)cuw4_alloc(16, 16);
        cuw4_free(foreign, 16, 1);
    }, "does not belong to the allocator");
}

TEST(Api, Diagnostics) {
    expect_fresh_death(diagnostics_config, [] {
        void* ptr = cuw4_alloc(100, 16);
        (void)cuw4_alloc(100, 16);
        cuw4_free(ptr, 100, 16);
        cuw4_free(ptr, 100, 16);
    }, "double free");
    expect_fresh_death(diagnostics_config, [] { cuw4_free(cuw4_alloc(100, 16), 200, 16); }, "size");
    // the first address of an allocation is known to the shadow, addresses inside are not
    expect_fresh_death(diagnostics_config, [] {
        cuw4_free((char*)cuw4_alloc_short_term(100, 16) + 32, 32, 16);
    }, "there is no allocation at this address");
    for (AllocFunction alloc : {cuw4_alloc, cuw4_alloc_short_term}) {
        expect_fresh_death(std::string{diagnostics_config} + no_segments_config, [&] {
            cuw4_free((char*)alloc(100, 16) + 32, 32, 16);
        }, "there is no allocation at this address");
    }
    // pools know where chunks begin even without the shadow
    for (const char* config : {diagnostics_config, ""}) {
        expect_fresh_death(config, [] {
            cuw4_free((char*)cuw4_alloc(100, 16) + 32, 32, 16);
        }, "there is no allocation of a pool at this address");
        expect_fresh_death(config, [] {
            void* ptr = cuw4_alloc(100, 16);
            std::thread{[&] { cuw4_free((char*)ptr + 32, 100, 16); }}.join();
        }, "there is no allocation of a pool at this address");
    }
    // freed by two other threads at once, the owner has not noticed any of the frees yet
    for (AllocFunction alloc : {cuw4_alloc, cuw4_alloc_short_term}) {
        expect_fresh_death(diagnostics_config, [&] {
            void* ptr = alloc(100, 16);
            run_threads(2, [&](uint) { cuw4_free(ptr, 100, 16); });
        }, "double free");
    }
    // a piece in the middle of a batch
    expect_fresh_death(diagnostics_config, [] {
        cuw4_free((char*)cuw4_alloc_batch(10, 100, 16) + 5 * 128, 128, 16);
    }, "size mismatch");
    expect_fresh_death(diagnostics_config, [] {
        void* piece = (char*)cuw4_alloc_batch(10, 100, 16) + 5 * 128;
        run_threads(2, [&](uint) { cuw4_free(piece, 100, 16); });
    }, "double free");
    expect_fresh_success(diagnostics_config, [] {
        for (int i = 0; i < 1000; i++) {
            cuw4_free(cuw4_alloc(i, 16), i, 16);
        }
        return true;
    });
}
