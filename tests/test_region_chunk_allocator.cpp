#include "cuw4/core/region_chunk_allocator.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common/checks.hpp"
#include "common/heap_sharing.hpp"
#include "common/processes.hpp"
#include "common/threads.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/fast_arena.hpp"
#include "cuw4/sys/huge_pages.hpp"

using namespace cuw4;

namespace {
    using enum HeapSharing;

    constexpr RcaDiagnostics no_diagnostics{};
    constexpr RcaDiagnostics all_diagnostics{.alloc_shadow = true, .chunk_shadow = true};

    // 4, 2 and 1 slots in the regions of small_config
    constexpr uint64 small_cache_size_log2 = 14;

    // regions of 32, 16 and 8 chunks, 4 splits
    RcaConfig small_config(bool retain = false, uint64 region_cache_size_log2 = 0) {
        return {
            .region_size_log2 = 17,
            .min_chunk_size_log2 = 12,
            .max_chunk_size_log2 = 14,
            .splits_log2 = 2,
            .page_size_log2 = 12,
            .retain = retain,
            .region_cache_size_log2 = region_cache_size_log2,
        };
    }

    // two chunks of 1 GiB
    RcaConfig huge_config(uint64 page_size_log2) {
        return {
            .region_size_log2 = 31,
            .min_chunk_size_log2 = 30,
            .max_chunk_size_log2 = 30,
            .splits_log2 = 1,
            .page_size_log2 = page_size_log2,
        };
    }

    // Rca with its own memory. Everything is visible to forked children if the heap is shared.
    struct TestRca {
        TestRca(const RcaConfig& rca_config, const RcaDiagnostics& diagnostics, HeapSharing sharing) : sharing{sharing} {
            RcaLayout layout = rca_layout(rca_config, diagnostics);
            config = {
                .rca = rca_config,
                .diagnostics = diagnostics,
                .sharing = sharing,
                .regions = reserve(layout.regions_size, layout.regions_alignment),
                .handles = commit(reserve(layout.handles_size)),
                .links = commit(reserve(layout.links_size)),
                .shadow = reserve(layout.shadow_size),
                .owners = commit(reserve(layout.owners_size)),
            };
            memory = commit(reserve(sizeof(RegionChunkAllocator)));
            view = RegionChunkAllocatorView::create(memory, config);
        }

        TestRca(const TestRca&) = delete;

        ~TestRca() {
            unpoison_memory(config.handles.ptr, config.handles.size);
            for (VMemRange range : ranges) {
                EXPECT_TRUE(vmem_release(range));
            }
        }

        Memory reserve(uint64 size, uint64 alignment = 1) {
            if (!size) {
                return {};
            }
            ranges.push_back(vmem_reserve(size, alignment, sharing));
            EXPECT_TRUE(ranges.back());
            return {ranges.back().ptr, size};
        }

        Memory commit(Memory memory) {
            if (memory) {
                EXPECT_TRUE(vmem_commit(memory.ptr, align(memory.size, vmem_page_size()), sharing));
            }
            return memory;
        }

        RegionChunkAllocatorView* operator->() {
            return &view;
        }

        std::vector<Chunk> allocate_all(uint32 region, uint32 hint = 0) {
            std::vector<Chunk> chunks;
            for (Chunk chunk = view.allocate(region, hint); chunk; chunk = view.allocate(region, hint)) {
                chunks.push_back(chunk);
            }
            return chunks;
        }

        // the number of different chunks that can be allocated from the region, they are given back
        uint64 count_available(uint32 region) {
            std::vector<Chunk> chunks = allocate_all(region);
            std::set<void*> addresses;
            for (const Chunk& chunk : chunks) {
                addresses.insert(chunk.memory);
                view.deallocate(chunk, 0);
            }
            return addresses.size();
        }

        HeapSharing sharing;
        std::vector<VMemRange> ranges;
        RegionChunkAllocatorConfig config;
        Memory memory;
        RegionChunkAllocatorView view;
    };

    // Makes commit and decommit of private memory fail: there is no mapping. The range is reserved again by the destructor.
    // tsan maps blocks of 256 KiB for itself at any moment. A page on each side, if there is nothing yet, keeps the hole from being a part
    // of a bigger one where such a block fits.
    struct UnmappedRange {
        explicit UnmappedRange(Memory memory) : memory{memory} {
            const uint64 page = vmem_page_size();
            for (void* ptr : {(void*)((char*)memory.ptr - page), (void*)((char*)memory.ptr + memory.size)}) {
                if (mmap(ptr, page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == ptr) {
                    guards.push_back(ptr);
                }
            }
            EXPECT_EQ(munmap(memory.ptr, memory.size), 0);
        }

        UnmappedRange(const UnmappedRange&) = delete;

        ~UnmappedRange() {
            int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE;
            EXPECT_EQ(mmap(memory.ptr, memory.size, PROT_NONE, flags, -1, 0), memory.ptr);
            for (void* ptr : guards) {
                EXPECT_EQ(munmap(ptr, vmem_page_size()), 0);
            }
        }

        Memory memory;
        std::vector<void*> guards;
    };

    uint64 num_resident_pages(Memory memory) {
        std::vector<unsigned char> pages(memory.size / vmem_page_size());
        EXPECT_EQ(mincore(memory.ptr, memory.size, pages.data()), 0);
        return (uint64)std::count_if(pages.begin(), pages.end(), [](unsigned char page) { return page & 1; });
    }

    void fill(Memory memory, char value) {
        std::memset(memory.ptr, value, memory.size);
    }

    bool is_filled_with(Memory memory, char value) {
        auto* data = (const char*)memory.ptr;
        return std::all_of(data, data + memory.size, [value](char byte) { return byte == value; });
    }

    // all combinations of retain and the cache
    std::vector<RcaConfig> small_configs() {
        return {
            small_config(false), small_config(false, small_cache_size_log2), small_config(true), small_config(true, small_cache_size_log2)
        };
    }

    void expect_region_stats(TestRca& rca, uint32 region, uint64 total, uint64 used, uint64 committed) {
        RcaRegionStats stats = rca->stats().regions[region];
        EXPECT_EQ(stats.total, total);
        EXPECT_EQ(stats.used, used);
        EXPECT_EQ(stats.committed, committed);
    }

    bool has_free_gigantic_page() {
        std::ifstream file{"/sys/kernel/mm/hugepages/hugepages-1048576kB/free_hugepages"};
        uint64 free = 0;
        return file >> free && free > 0;
    }

    struct RcaTest : testing::TestWithParam<HeapSharing> {};

    using RcaDeathTest = RcaTest;
}

INSTANTIATE_TEST_SUITE_P(HeapSharing, RcaTest, testing::Values(Private, Shared));
INSTANTIATE_TEST_SUITE_P(HeapSharing, RcaDeathTest, testing::Values(Private, Shared));

TEST(Rca, Layout) {
    RcaLayout layout = rca_layout(small_config(), no_diagnostics);
    EXPECT_EQ(layout.regions_size, 3u << 17);
    EXPECT_EQ(layout.regions_alignment, 1u << 14);
    // 56 chunks and 8 indexes that are not used
    EXPECT_EQ(layout.handles_size, 64 * conf_handle_size);
    EXPECT_EQ(layout.links_size, 64 * sizeof(uint32));
    EXPECT_EQ(layout.shadow_size, 0u);
    EXPECT_EQ(layout.owners_size, 0u);

    layout = rca_layout(small_config(), all_diagnostics);
    // every region has as much as the first one
    EXPECT_EQ(layout.shadow_size, 3 * 32 * vmem_page_size());
    EXPECT_EQ(layout.owners_size, 64 * sizeof(void*));

    testing::internal::CaptureStderr();
    EXPECT_EQ(rca_layout({}, no_diagnostics).regions_size, 0u);
    testing::internal::GetCapturedStderr();
}

TEST(Rca, InvalidConfig) {
    TestRca rca{small_config(), all_diagnostics, Private};
    ASSERT_TRUE(rca.view);
    alignas(RegionChunkAllocator) static char memory[sizeof(RegionChunkAllocator)];
    auto create = [&](auto&& change) {
        RegionChunkAllocatorConfig config = rca.config;
        change(config);
        return (bool)RegionChunkAllocatorView::create(Memory::from(memory, sizeof(memory)), config);
    };
    EXPECT_TRUE(create([](auto&) {}));

    testing::internal::CaptureStderr();
    EXPECT_FALSE(RegionChunkAllocatorView::create({}, rca.config));
    EXPECT_FALSE(RegionChunkAllocatorView::create({memory, sizeof(memory) - 1}, rca.config));
    EXPECT_FALSE(create([](auto& config) { config.rca.splits_log2 = 5; }));
    for (Memory RegionChunkAllocatorConfig::* field : {
             &RegionChunkAllocatorConfig::regions,
             &RegionChunkAllocatorConfig::handles,
             &RegionChunkAllocatorConfig::links,
             &RegionChunkAllocatorConfig::shadow,
             &RegionChunkAllocatorConfig::owners,
         }) {
        EXPECT_FALSE(create([&](auto& config) { config.*field = {}; }));
        EXPECT_FALSE(create([&](auto& config) { (config.*field).size--; }));
        EXPECT_FALSE(create([&](auto& config) { (config.*field).ptr = (char*)(config.*field).ptr + 1; }));
    }
    testing::internal::GetCapturedStderr();
}

TEST_P(RcaTest, ChunksDoNotOverlap) {
    TestRca rca{small_config(), all_diagnostics, GetParam()};
    ASSERT_TRUE(rca.view);
    ASSERT_EQ(rca->num_regions(), 3u);
    EXPECT_EQ(rca->max_chunk_size(), 1u << 14);

    std::vector<Chunk> chunks;
    for (uint32 region = 0; region < 3; region++) {
        for (const Chunk& chunk : rca.allocate_all(region, region)) {
            ASSERT_EQ(chunk.size, 1u << (12 + region));
            ASSERT_EQ(chunk.location.region, region);
            ASSERT_TRUE(is_aligned(chunk.memory, chunk.size));
            ASSERT_EQ(chunk.handle.size, conf_handle_size);
            ASSERT_TRUE(is_aligned(chunk.handle.ptr, conf_cacheline));
            ASSERT_EQ(rca->locate_handle((char*)chunk.memory + chunk.size - 1), chunk.handle.ptr);
            ASSERT_EQ(chunk.shadow.size, vmem_page_size());
            ASSERT_TRUE(is_aligned(chunk.shadow.ptr, vmem_page_size()));
            auto value = (char)(chunks.size() + 1);
            fill({chunk.memory, chunk.size}, value);
            fill(chunk.handle, value);
            fill(chunk.shadow, value);
            chunks.push_back(chunk);
        }
    }
    ASSERT_EQ(chunks.size(), 56u);
    for (uint64 i = 0; i < chunks.size(); i++) {
        auto value = (char)(i + 1);
        ASSERT_TRUE(is_filled_with({chunks[i].memory, chunks[i].size}, value)) << i;
        ASSERT_TRUE(is_filled_with(chunks[i].handle, value)) << i;
        ASSERT_TRUE(is_filled_with(chunks[i].shadow, value)) << i;
    }
}

// sizes of the default config, more than there is physical memory
TEST_P(RcaTest, BigRegions) {
    TestRca rca{
        {.region_size_log2 = 36, .min_chunk_size_log2 = 21, .max_chunk_size_log2 = 26, .splits_log2 = 4, .page_size_log2 = 12},
        all_diagnostics,
        GetParam()
    };
    ASSERT_TRUE(rca.view);
    for (uint32 region = 0; region < 6; region++) {
        // chunks at the beginning of the first split and of the last one
        for (uint32 hint : {0, 15}) {
            Chunk chunk = rca->allocate(region, hint);
            ASSERT_TRUE(chunk);
            EXPECT_EQ((uint64)((char*)chunk.memory - (char*)rca.config.regions.ptr), (region * 16 + hint) * (uint64{1} << 32));
            EXPECT_EQ(chunk.shadow.size, chunk.size / 4);
            *((char*)chunk.memory + chunk.size - 1) = 1;
            *((char*)chunk.shadow.ptr + chunk.shadow.size - 1) = 1;
            rca->deallocate(chunk, 0);
        }
        expect_region_stats(rca, region, uint64{1} << (15 - region), 0, 0);
    }
}

// The allocation shadow of a chunk of 1 GiB has 256 MiB, but only pages with records that are used take memory.
TEST_P(RcaTest, ShadowIsLazy) {
    TestRca rca{huge_config(12), all_diagnostics, GetParam()};
    Chunk chunk = rca->allocate(0, 0);
    ASSERT_TRUE(chunk);
    ASSERT_EQ(chunk.shadow.size, uint64{1} << 28);
    alignas(conf_owner_alignment) char owner[1];
    FastArenaView arena = FastArenaView::create(chunk.handle, {
        .owner = owner,
        .type = 0,
        .memory = chunk.memory,
        .memory_size = chunk.size,
        .shadow = chunk.shadow,
    });
    ASSERT_TRUE(arena);
    EXPECT_EQ(num_resident_pages(chunk.shadow), 0u);

    void* ptr = arena.allocate(chunk.size, 32);
    ASSERT_EQ(ptr, chunk.memory);
    arena.deallocate(ptr, chunk.size);
    arena.reset();
    uint64 num_resident = num_resident_pages(chunk.shadow);
    EXPECT_GE(num_resident, 1u);
    EXPECT_LE(num_resident, (1 << 21) / vmem_page_size()); // the system may use a huge page

    unpoison_memory(chunk.memory, chunk.size);
    rca->deallocate(chunk, 0);
    EXPECT_EQ(num_resident_pages(chunk.shadow), 0u);
}

TEST_P(RcaTest, ShadowIsEmptyIfDisabled) {
    TestRca rca{small_config(), no_diagnostics, GetParam()};
    EXPECT_FALSE(rca->allocate(0, 0).shadow);
    EXPECT_FALSE(rca->chunk_shadow());
}

TEST_P(RcaTest, Exhaustion) {
    for (const RcaConfig& config : small_configs()) {
        TestRca rca{config, no_diagnostics, GetParam()};
        std::vector<Chunk> chunks = rca.allocate_all(1, 3);
        ASSERT_EQ(chunks.size(), 16u);
        EXPECT_FALSE(rca->allocate(1, 0));
        // other regions are not affected
        EXPECT_EQ(rca.count_available(0), 32u);
        EXPECT_EQ(rca.count_available(2), 8u);

        // the only free chunk is found from any split
        for (uint32 i = 0; i < 16; i++) {
            rca->deallocate(chunks[i], 0);
            Chunk chunk = rca->allocate(1, i / 3);
            ASSERT_TRUE(chunk);
            EXPECT_EQ(chunk.memory, chunks[i].memory);
            EXPECT_EQ(chunk.handle.ptr, chunks[i].handle.ptr);
            EXPECT_FALSE(rca->allocate(1, i));
        }
        for (const Chunk& chunk : chunks) {
            rca->deallocate(chunk, 0);
        }
        EXPECT_EQ(rca.count_available(1), 16u);
    }
}

TEST_P(RcaTest, FindRegion) {
    TestRca rca{small_config(), no_diagnostics, GetParam()};
    EXPECT_EQ(rca->allocate(rca->find_region(1), 0).size, 1u << 12);
    EXPECT_EQ(rca->allocate(rca->find_region((1 << 12) + 1), 0).size, 1u << 13);
    EXPECT_EQ(rca->allocate(rca->find_region(rca->max_chunk_size()), 0).size, rca->max_chunk_size());
    EXPECT_EQ(rca->find_region(rca->max_chunk_size() + 1), rca->num_regions());
    EXPECT_FALSE(rca->allocate(rca->find_region(rca->max_chunk_size() + 1), 0));
    EXPECT_FALSE(rca->allocate(0xFFFFFFFF, 0));
}

TEST_P(RcaTest, LocateFindsChunkByAnyPointer) {
    TestRca rca{small_config(), all_diagnostics, GetParam()};
    for (uint32 region = 0; region < 3; region++) {
        for (const Chunk& chunk : rca.allocate_all(region)) {
            for (uint64 offset : {uint64{0}, uint64{1}, chunk.size / 2, chunk.size - 1}) {
                const void* ptr = (char*)chunk.memory + offset;
                ASSERT_TRUE(rca->owns(ptr));
                Chunk located = rca->locate(ptr);
                ASSERT_EQ(located.memory, chunk.memory);
                ASSERT_EQ(located.size, chunk.size);
                ASSERT_EQ(located.handle.ptr, chunk.handle.ptr);
                ASSERT_EQ(located.handle.size, chunk.handle.size);
                ASSERT_EQ(located.shadow.ptr, chunk.shadow.ptr);
                ASSERT_EQ(located.shadow.size, chunk.shadow.size);
                ASSERT_EQ(located.location.region, chunk.location.region);
                ASSERT_EQ(located.location.chunk, chunk.location.chunk);
                ASSERT_EQ(located.location.handle, chunk.location.handle);
            }
        }
    }
}

TEST_P(RcaDeathTest, ForeignPointers) {
    TestRca rca{small_config(), no_diagnostics, GetParam()};
    auto* first = (char*)rca.config.regions.ptr;
    char* last = first + rca.config.regions.size - 1;
    int local = 0;
    EXPECT_TRUE(rca->owns(first));
    EXPECT_TRUE(rca->owns(last));
    std::vector<void*> foreign{first - 1, last + 1, nullptr, (void*)~uintptr{0}, &local, rca.config.handles.ptr};
    for (void* ptr : foreign) {
        EXPECT_FALSE(rca->owns(ptr)) << ptr;
        EXPECT_ASSERT(rca->locate(ptr), "pointer does not belong to the rca");
        EXPECT_DEATH(rca->deallocate({.memory = ptr}, 0), "chunk does not belong to the rca");
    }
}

TEST_P(RcaDeathTest, InvalidChunk) {
    TestRca rca{small_config(), no_diagnostics, GetParam()};
    Chunk chunk = rca->allocate(1, 0);
    Chunk inner = chunk;
    inner.memory = (char*)inner.memory + 16;
    EXPECT_DEATH(rca->deallocate(inner, 0), "invalid chunk");
    Chunk other = chunk;
    other.location.handle++;
    EXPECT_DEATH(rca->deallocate(other, 0), "invalid chunk");
    EXPECT_DEATH(rca->deallocate({}, 0), "chunk does not belong to the rca");
    rca->deallocate(chunk, 0);
}

TEST_P(RcaTest, DeallocateReturnsMemory) {
    TestRca rca{small_config(), all_diagnostics, GetParam()};
    Chunk chunk = rca->allocate(2, 0);
    Memory memory{chunk.memory, chunk.size};
    EXPECT_EQ(num_resident_pages(memory), 0u);
    fill(memory, 1);
    fill(chunk.shadow, 1);
    EXPECT_EQ(num_resident_pages(memory), 4u);
    EXPECT_EQ(num_resident_pages(chunk.shadow), 1u);
    rca->deallocate(chunk, 0);
    EXPECT_EQ(num_resident_pages(memory), 0u);
    EXPECT_EQ(num_resident_pages(chunk.shadow), 0u);

    Chunk again = rca->allocate(2, 0);
    ASSERT_EQ(again.memory, chunk.memory);
    fill(memory, 2);
    fill(chunk.shadow, 2);
    EXPECT_TRUE(is_filled_with(memory, 2));
}

TEST_P(RcaTest, RetainKeepsMemory) {
    TestRca rca{small_config(true), all_diagnostics, GetParam()};
    Chunk chunk = rca->allocate(2, 0);
    Memory memory{chunk.memory, chunk.size};
    fill(memory, 1);
    fill(chunk.shadow, 1);
    rca->deallocate(chunk, 0);
    EXPECT_EQ(num_resident_pages(memory), 4u);
    EXPECT_EQ(num_resident_pages(chunk.shadow), 1u);

    // found from another split: it is better than to commit a new one
    Chunk again = rca->allocate(2, 2);
    ASSERT_EQ(again.memory, chunk.memory);
    EXPECT_TRUE(is_filled_with(memory, 1));
    EXPECT_NE(rca->allocate(2, 0).memory, chunk.memory);
}

TEST_P(RcaTest, CachedChunkIsPassedAsItIs) {
    TestRca rca{small_config(false, small_cache_size_log2), all_diagnostics, GetParam()};
    Chunk chunk = rca->allocate(0, 0);
    Memory memory{chunk.memory, chunk.size};
    fill(memory, 1);
    fill(chunk.handle, 2);
    fill(chunk.shadow, 3);
    rca->deallocate(chunk, 0);
    expect_region_stats(rca, 0, 32, 0, 1);

    // from another split and another slot
    Chunk again = rca->allocate(0, 3);
    ASSERT_EQ(again.memory, chunk.memory);
    EXPECT_TRUE(is_filled_with(memory, 1));
    EXPECT_TRUE(is_filled_with(again.handle, 2));
    EXPECT_TRUE(is_filled_with(again.shadow, 3));
    expect_region_stats(rca, 0, 32, 1, 1);
    EXPECT_NE(rca->allocate(0, 0).memory, chunk.memory);
}

TEST_P(RcaTest, CacheIsLimited) {
    TestRca rca{small_config(false, small_cache_size_log2), all_diagnostics, GetParam()};
    for (uint32 region = 0; region < 3; region++) {
        const uint32 num_slots = 4 >> region;
        std::vector<Chunk> chunks = rca.allocate_all(region);
        for (uint32 i = 0; i < chunks.size(); i++) {
            fill({chunks[i].memory, chunks[i].size}, 1);
            rca->deallocate(chunks[i], i / 3);
            expect_region_stats(rca, region, chunks.size(), chunks.size() - i - 1, chunks.size() - i - 1 + std::min(i + 1, num_slots));
            // chunks that found no slot are decommitted
            EXPECT_EQ(num_resident_pages({chunks[i].memory, chunks[i].size}), i < num_slots ? chunks[i].size / vmem_page_size() : 0);
        }
        EXPECT_EQ(rca.count_available(region), chunks.size());

        rca->trim();
        expect_region_stats(rca, region, chunks.size(), 0, 0);
        for (const Chunk& chunk : chunks) {
            EXPECT_EQ(num_resident_pages({chunk.memory, chunk.size}), 0u);
            EXPECT_EQ(num_resident_pages(chunk.shadow), 0u);
        }
        EXPECT_EQ(rca.count_available(region), chunks.size());
    }
}

TEST_P(RcaTest, TrimKeepsRetainedChunks) {
    TestRca rca{small_config(true, small_cache_size_log2), no_diagnostics, GetParam()};
    Chunk chunk = rca->allocate(0, 0);
    rca->deallocate(chunk, 0);
    rca->trim();
    expect_region_stats(rca, 0, 32, 0, 1);
    EXPECT_EQ(rca->allocate(0, 1).memory, chunk.memory);
}

TEST_P(RcaDeathTest, HandlesOfCachedChunksArePoisoned) {
    TestRca rca{small_config(false, small_cache_size_log2), no_diagnostics, GetParam()};
    Chunk chunk = rca->allocate(0, 0);
    auto* handle = (volatile char*)chunk.handle.ptr;
    rca->deallocate(chunk, 0);
    if (conf_asan_enabled && GetParam() == Private) {
        EXPECT_DEATH(handle[0] = 1, "use-after-poison");
    }
    ASSERT_EQ(rca->allocate(0, 0).handle.ptr, chunk.handle.ptr);
    handle[0] = 1;
}

TEST_P(RcaTest, Stats) {
    for (bool retain : {false, true}) {
        TestRca rca{small_config(retain), no_diagnostics, GetParam()};
        EXPECT_EQ(rca->stats().num_regions, 3u);
        expect_region_stats(rca, 0, 32, 0, 0);
        expect_region_stats(rca, 1, 16, 0, 0);
        expect_region_stats(rca, 2, 8, 0, 0);
        expect_region_stats(rca, 3, 0, 0, 0);

        std::vector<Chunk> chunks;
        for (uint32 hint = 0; hint < 5; hint++) {
            chunks.push_back(rca->allocate(1, hint));
        }
        expect_region_stats(rca, 1, 16, 5, 5);
        rca->deallocate(chunks[0], 0);
        rca->deallocate(chunks[1], 0);
        expect_region_stats(rca, 1, 16, 3, retain ? 5 : 3);
        chunks[0] = rca->allocate(1, 0);
        expect_region_stats(rca, 1, 16, 4, retain ? 5 : 4);

        std::vector<Chunk> rest = rca.allocate_all(1);
        EXPECT_EQ(rest.size(), 12u);
        expect_region_stats(rca, 1, 16, 16, 16);
        expect_region_stats(rca, 0, 32, 0, 0);
        expect_region_stats(rca, 2, 8, 0, 0);
    }
}

// shared memory is not committed explicitly, so only private one can fail
TEST(Rca, CommitFailure) {
    TestRca rca{small_config(), all_diagnostics, Private};
    // memory of chunks, then only their shadows
    for (Memory memory : {Memory{rca.config.regions.ptr, 1 << 17}, Memory{rca.config.shadow.ptr, 32 * vmem_page_size()}}) {
        {
            UnmappedRange unmapped{memory};
            // more attempts than there are chunks: nothing is lost
            for (uint32 i = 0; i < 100; i++) {
                ASSERT_FALSE(rca->allocate(0, i));
            }
            expect_region_stats(rca, 0, 32, 0, 0);
            EXPECT_EQ(rca.count_available(1), 16u);
        }
        std::vector<Chunk> chunks = rca.allocate_all(0);
        EXPECT_EQ(chunks.size(), 32u);
        for (const Chunk& chunk : chunks) {
            fill({chunk.memory, chunk.size}, 1);
            fill(chunk.shadow, 1);
            rca->deallocate(chunk, 0);
        }
        expect_region_stats(rca, 0, 32, 0, 0);
    }
}

// a chunk that cannot be committed must not hide committed ones, wherever they are
TEST(Rca, RetainedChunksAreAvailableAfterCommitFailure) {
    TestRca rca{small_config(true), no_diagnostics, Private};
    std::vector<Chunk> chunks{rca->allocate(0, 0), rca->allocate(0, 0), rca->allocate(0, 2)};
    Memory rest{(char*)chunks[1].memory + chunks[1].size, 6 * chunks[1].size};
    UnmappedRange unmapped{rest};
    rca->deallocate(chunks[0], 0);
    rca->deallocate(chunks[1], 0);
    rca->deallocate(chunks[2], 0);
    for (uint32 round = 0; round < 10; round++) {
        std::vector<Chunk> found;
        for (uint32 i = 0; i < 3; i++) {
            found.push_back(rca->allocate(0, 0));
            ASSERT_TRUE(found.back());
        }
        EXPECT_FALSE(rca->allocate(0, 0));
        for (const Chunk& chunk : found) {
            rca->deallocate(chunk, 0);
        }
    }
}

TEST(Rca, DecommitFailure) {
    TestRca rca{small_config(), no_diagnostics, Private};
    std::vector<Chunk> chunks = rca.allocate_all(2);
    {
        UnmappedRange unmapped{Memory{chunks[0].memory, chunks[0].size}};
        rca->deallocate(chunks[0], 0);
        expect_region_stats(rca, 2, 8, 7, 7);
        EXPECT_FALSE(rca->allocate(2, 0));
    }
    Chunk chunk = rca->allocate(2, 0);
    ASSERT_EQ(chunk.memory, chunks[0].memory);
    fill({chunk.memory, chunk.size}, 1);
    expect_region_stats(rca, 2, 8, 8, 8);
}

TEST_P(RcaDeathTest, HandlesOfReleasedChunksArePoisoned) {
    TestRca rca{small_config(), no_diagnostics, GetParam()};
    Chunk chunk = rca->allocate(0, 0);
    auto* handle = (volatile char*)chunk.handle.ptr;
    handle[0] = 1;
    rca->deallocate(chunk, 0);
    if (conf_asan_enabled && GetParam() == Private) {
        EXPECT_DEATH(handle[0] = 1, "use-after-poison");
    }
    ASSERT_EQ(rca->allocate(0, 0).handle.ptr, chunk.handle.ptr);
    handle[0] = 1;
    handle[conf_handle_size - 1] = 1;
}

TEST_P(RcaDeathTest, ChunkShadow) {
    TestRca rca{small_config(), all_diagnostics, GetParam()};
    Chunk chunk = rca->allocate(2, 0);
    int owner = 0;
    rca->chunk_shadow().set_owner(chunk.location.handle, &owner);
    EXPECT_EQ(rca->chunk_shadow().owner(rca->locate(chunk.memory).location.handle), &owner);
    EXPECT_DEATH(rca->chunk_shadow().set_owner(chunk.location.handle, &owner), "chunk already has an owner");
    EXPECT_DEATH(rca->chunk_shadow().owner(64), "invalid handle");
    rca->chunk_shadow().reset_owner(chunk.location.handle, &owner);
}

TEST_P(RcaTest, TransparentHugePages) {
    TestRca rca{
        {.region_size_log2 = 23, .min_chunk_size_log2 = 21, .max_chunk_size_log2 = 22, .splits_log2 = 0, .page_size_log2 = 21},
        no_diagnostics,
        GetParam()
    };
    bool supported = access("/sys/kernel/mm/transparent_hugepage", F_OK) == 0;
    EXPECT_EQ(rca->pages(), supported ? VMemPages::TransparentHuge : VMemPages::Regular);
    Chunk chunk = rca->allocate(0, 0);
    Memory memory{chunk.memory, chunk.size};
    fill(memory, 1);
    rca->deallocate(chunk, 0);
    EXPECT_EQ(num_resident_pages(memory), 0u);
    EXPECT_EQ(rca.count_available(0), 4u);
    EXPECT_EQ(rca.count_available(1), 2u);
}

// The size is not supported by the system or the heap is private: the rca works with regular memory.
TEST_P(RcaTest, HugeTlbFallback) {
    for (uint64 page_size_log2 : {22, 30}) {
        if (GetParam() == Shared && system_huge_page_sizes().contains(page_size_log2)) {
            continue;
        }
        TestRca rca{huge_config(page_size_log2), no_diagnostics, GetParam()};
        ASSERT_TRUE(rca.view);
        EXPECT_EQ(rca->pages(), VMemPages::Regular);
        std::vector<Chunk> chunks = rca.allocate_all(0);
        ASSERT_EQ(chunks.size(), 2u);
        Memory page{(char*)chunks[1].memory + chunks[1].size - vmem_page_size(), vmem_page_size()};
        fill(page, 1);
        EXPECT_EQ(num_resident_pages(page), 1u);
        rca->deallocate(chunks[1], 0);
        EXPECT_EQ(num_resident_pages(page), 0u);
    }
}

TEST(Rca, HugeTlbWithoutFreePages) {
    if (!system_huge_page_sizes().contains(30)) {
        GTEST_SKIP() << "hugetlb pages of 1 GiB are not supported by the system";
    }
    if (has_free_gigantic_page()) {
        GTEST_SKIP() << "the system has free hugetlb pages of 1 GiB";
    }
    TestRca rca{huge_config(30), all_diagnostics, Shared};
    ASSERT_TRUE(rca.view);
    ASSERT_EQ(rca->pages(), VMemPages::HugeTlb);
    for (uint32 i = 0; i < 10; i++) {
        ASSERT_FALSE(rca->allocate(0, i));
    }
    expect_region_stats(rca, 0, 2, 0, 0);
    // the same in another process
    EXPECT_TRUE(run_child([&] { return !rca->allocate(0, 0); }));
}

TEST(Rca, HugeTlbChunksAreRetained) {
    if (!has_free_gigantic_page()) {
        GTEST_SKIP() << "the system has no free hugetlb pages of 1 GiB";
    }
    TestRca rca{huge_config(30), no_diagnostics, Shared};
    ASSERT_EQ(rca->pages(), VMemPages::HugeTlb);
    Chunk chunk = rca->allocate(0, 0);
    ASSERT_TRUE(chunk);
    *(char*)chunk.memory = 1;
    rca->deallocate(chunk, 0);
    expect_region_stats(rca, 0, 2, 0, 1);
    ASSERT_EQ(rca->allocate(0, 1).memory, chunk.memory);
    EXPECT_EQ(*(char*)chunk.memory, 1);
}

namespace {
    // Allocates and deallocates random chunks, checks that nobody else uses them. Returns true if everything is fine.
    // The chunk shadow aborts if a chunk is given to two owners.
    bool churn(RegionChunkAllocatorView rca, uint32 id, uint num_operations, uint64 max_held) {
        std::minstd_rand random{id + 1};
        std::vector<Chunk> held;
        // identifies the owner, never dereferenced
        auto* owner = (const void*)(uintptr)(id + 1);
        bool valid = true;
        auto deallocate = [&] {
            uint64 i = random() % held.size();
            Chunk chunk = held[i];
            held[i] = held.back();
            held.pop_back();
            for (Memory memory : {Memory{chunk.memory, sizeof(uint32)}, chunk.handle, chunk.shadow}) {
                valid &= *(uint32*)memory.ptr == id;
            }
            rca.chunk_shadow().reset_owner(chunk.location.handle, owner);
            rca.deallocate(chunk, id);
        };
        for (uint i = 0; i < num_operations; i++) {
            if (held.size() < max_held && random() % 3) {
                if (Chunk chunk = rca.allocate(random() % rca.num_regions(), id)) {
                    rca.chunk_shadow().set_owner(chunk.location.handle, owner);
                    // not atomic: ownership of a chunk must be enough
                    for (Memory memory : {Memory{chunk.memory, sizeof(uint32)}, chunk.handle, chunk.shadow}) {
                        *(uint32*)memory.ptr = id;
                    }
                    held.push_back(chunk);
                }
            } else if (!held.empty()) {
                deallocate();
            }
        }
        while (!held.empty()) {
            deallocate();
        }
        return valid;
    }

    void expect_all_available(TestRca& rca) {
        EXPECT_EQ(rca.count_available(0), 32u);
        EXPECT_EQ(rca.count_available(1), 16u);
        EXPECT_EQ(rca.count_available(2), 8u);
    }
}

// more chunks are wanted than there are
TEST_P(RcaTest, ThreadsGetDifferentChunks) {
    constexpr uint num_threads = 8;
    for (const RcaConfig& config : small_configs()) {
        TestRca rca{config, all_diagnostics, GetParam()};
        std::atomic<uint> num_failed{};
        std::atomic<uint> num_running{num_threads};
        run_threads(num_threads + 1, [&](uint thread) {
            if (thread < num_threads) {
                num_failed += !churn(rca.view, thread, 10000, 10);
                num_running--;
                return;
            }
            while (num_running) {
                RcaStats stats = rca->stats();
                for (const RcaRegionStats& region : stats.regions) {
                    ASSERT_LE(region.used, region.total);
                    ASSERT_LE(region.committed, region.total);
                }
            }
        });
        EXPECT_EQ(num_failed, 0u);
        for (uint32 region = 0; region < 3; region++) {
            RcaRegionStats stats = rca->stats().regions[region];
            EXPECT_EQ(stats.used, 0u);
            if (!config.retain) {
                EXPECT_LE(stats.committed, rca.view.rca->specs.num_slots(region));
            }
        }
        rca->trim();
        for (uint32 region = 0; region < 3 && !config.retain; region++) {
            EXPECT_EQ(rca->stats().regions[region].committed, 0u);
        }
        expect_all_available(rca);
    }
}

TEST(Rca, ProcessesGetDifferentChunks) {
    for (const RcaConfig& config : small_configs()) {
        TestRca rca{config, all_diagnostics, Shared};
        std::vector<pid_t> children;
        for (uint32 id = 1; id <= 4; id++) {
            children.push_back(start_child([&] { return churn(rca.view, id, 10000, 20); }));
        }
        EXPECT_TRUE(churn(rca.view, 0, 10000, 20));
        for (pid_t child : children) {
            EXPECT_TRUE(wait_child(child));
        }
        expect_all_available(rca);
    }
}

TEST(Rca, ChunksArePassedBetweenProcesses) {
    TestRca rca{small_config(), all_diagnostics, Shared};
    Chunk from_parent = rca->allocate(0, 0);
    fill({from_parent.memory, from_parent.size}, 1);
    ASSERT_TRUE(run_child([&] {
        bool visible = is_filled_with({from_parent.memory, from_parent.size}, 1);
        rca->deallocate(from_parent, 0);
        Chunk chunk = rca->allocate(1, 0);
        fill({chunk.memory, chunk.size}, 2);
        fill(chunk.handle, 3);
        return visible && chunk;
    }));
    expect_region_stats(rca, 0, 32, 0, 0);
    expect_region_stats(rca, 1, 16, 1, 1);
    // the first chunk of the region is the one that the child has allocated
    Chunk from_child = rca->locate((char*)rca.config.regions.ptr + (1 << 17));
    EXPECT_TRUE(is_filled_with({from_child.memory, from_child.size}, 2));
    EXPECT_TRUE(is_filled_with(from_child.handle, 3));
    rca->deallocate(from_child, 0);
    expect_all_available(rca);
}

TEST(Rca, PrivateCopyInChildIsIndependent) {
    TestRca rca{small_config(), all_diagnostics, Private};
    Chunk chunk = rca->allocate(0, 0);
    fill({chunk.memory, chunk.size}, 1);
    ASSERT_TRUE(run_child([&] {
        bool located = rca->owns(chunk.memory) && rca->locate(chunk.memory).handle.ptr == chunk.handle.ptr;
        rca->deallocate(chunk, 0);
        return located;
    }));
    EXPECT_TRUE(is_filled_with({chunk.memory, chunk.size}, 1));
    expect_region_stats(rca, 0, 32, 1, 1);
}

// A killed process loses at most the chunk that it was working with, others continue to work.
TEST(Rca, KilledProcess) {
    constexpr uint num_rounds = 25;
    constexpr uint num_children = 4;
    for (RcaConfig config : small_configs()) {
        config.region_size_log2 = 21; // 512 chunks in the first region
        TestRca rca{config, no_diagnostics, Shared};
        for (uint round = 0; round < num_rounds; round++) {
            std::vector<pid_t> children;
            for (uint32 id = 0; id < num_children; id++) {
                children.push_back(start_child([&]() -> bool {
                    while (true) {
                        // the same split for all of them
                        if (Chunk chunk = rca->allocate(0, 0)) {
                            *(uint32*)chunk.handle.ptr = id;
                            rca->deallocate(chunk, 0);
                        }
                    }
                }));
            }
            usleep(5000);
            for (pid_t child : children) {
                ASSERT_EQ(kill(child, SIGKILL), 0);
                int status = 0;
                ASSERT_EQ(waitpid(child, &status, 0), child);
                ASSERT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
            }
        }
        uint64 available = rca.count_available(0);
        EXPECT_GE(available, 512 - num_rounds * num_children);
        EXPECT_LE(available, 512u);
        std::string name = std::string{"lost"} + (config.retain ? "_retained" : "") + (config.region_cache_size_log2 ? "_cached" : "");
        RecordProperty(name, (int)(512 - available));
    }
}
