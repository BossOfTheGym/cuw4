#include "cuw4/alloc/allocator.hpp"

#include <cstring>
#include <initializer_list>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <sys/mman.h>

#include "common/allocators.hpp"
#include "common/heap_sharing.hpp"

using namespace cuw4;

namespace {
    std::vector<AreaPart> all_parts(const AllocatorLayout& layout) {
        std::vector<AreaPart> parts{layout.allocator};
        for (const RcaAreaParts& rca : layout.rcas) {
            parts.insert(parts.end(), {rca.handles, rca.links, rca.owners});
        }
        parts.insert(parts.end(), {layout.tla_links, layout.tlas, layout.rcas[0].shadow, layout.rcas[1].shadow});
        parts.insert(parts.end(), {layout.rcas[0].regions, layout.rcas[1].regions});
        return parts;
    }

    struct AllocatorTest : testing::TestWithParam<HeapSharing> {};
}

INSTANTIATE_TEST_SUITE_P(HeapSharing, AllocatorTest, testing::Values(HeapSharing::Private, HeapSharing::Shared));

TEST(ArenaType, RawValues) {
    uint32 raw = 0;
    for (uint32 kind = 0; kind < num_arena_kinds; kind++) {
        for (uint32 category = 0; category < num_arena_categories; category++, raw++) {
            ArenaType type = ArenaType::from_raw(raw);
            EXPECT_EQ(type.category, (ArenaCategory)category);
            EXPECT_EQ(type.kind, (ArenaKind)kind);
            EXPECT_EQ(type.raw(), raw);
        }
    }
    EXPECT_EQ(rca_kind(ArenaCategory::Huge), RcaKind::Huge);
    EXPECT_EQ(rca_kind(ArenaCategory::LongTerm), RcaKind::Main);
}

TEST(AllocatorLimits, PoolSize) {
    AllocatorOptions options = small_options();
    TestAllocator test{options};
    const AllocatorLimits& limits = test.view.allocator->limits;
    for (ArenaCategory category : {ArenaCategory::General, ArenaCategory::LongTerm}) {
        EXPECT_EQ(limits.pool_size(category, 100, 16), PoolSize::power(7));
        EXPECT_EQ(limits.pool_size(category, 100, 32), PoolSize::power(7));
        EXPECT_EQ(limits.pool_size(category, 4096, 4096), PoolSize::power(12));
        EXPECT_FALSE(limits.pool_size(category, 4097, 16));
    }
    // the hot path asks before anything is checked
    for (auto [size, alignment] : std::initializer_list<std::pair<uint64, uint64>>{
        {0, 16}, {100, 0}, {0, 0}, {4097, 16}, {16, 8192}, {16, uint64{1} << 63}, {~uint64{}, 16}, {~uint64{} - 100, 4096}, {uint64{1} << 63, 32},
    }) {
        EXPECT_FALSE(limits.pool_size(size, alignment)) << size << " " << alignment;
    }
    EXPECT_FALSE(limits.pool_size(ArenaCategory::ShortTerm, 100, 16));
    EXPECT_FALSE(limits.pool_size(ArenaCategory::Huge, 100, 16));
    options.pool = {};
    TestAllocator without_pools{options};
    EXPECT_FALSE(without_pools.view.allocator->limits.pool_size(ArenaCategory::General, 100, 16));
}

// Pools and arenas in segments have limits of their own.
TEST(AllocatorLimits, FitsSegments) {
    using enum ArenaCategory;
    AllocatorOptions options = small_options();
    options.pool.max_size_log2 = 10;
    options.segment_arena.max_size_log2 = 11;
    TestAllocator test{options};
    const AllocatorLimits& limits = test.view.allocator->limits;
    for (auto [category, max_size] : {std::pair{General, 1024}, std::pair{LongTerm, 1024}, std::pair{ShortTerm, 2048}}) {
        EXPECT_TRUE(limits.fits_segments(category, 32));
        EXPECT_TRUE(limits.fits_segments(category, (uint64)max_size));
        EXPECT_FALSE(limits.fits_segments(category, (uint64)max_size + 32));
        // full size of an invalid request
        EXPECT_FALSE(limits.fits_segments(category, 0));
    }
    EXPECT_FALSE(limits.fits_segments(Huge, 32));

    options.segment_arena = {};
    TestAllocator without_arenas{options};
    EXPECT_TRUE(without_arenas.view.allocator->limits.fits_segments(General, 32));
    EXPECT_FALSE(without_arenas.view.allocator->limits.fits_segments(ShortTerm, 32));
}

TEST(AllocatorLayout, PartsDoNotOverlap) {
    for (const AllocatorOptions& options : {AllocatorOptions{}, small_options(), with_diagnostics(small_options())}) {
        AllocatorLayout layout = allocator_layout(options);
        uint64 end = 0;
        for (const AreaPart& part : all_parts(layout)) {
            if (part.size) {
                EXPECT_GE(part.offset, end);
                end = part.offset + part.size;
            }
        }
        EXPECT_LE(end, layout.size);
        EXPECT_EQ(layout.allocator.offset, 0u);
        EXPECT_LE(layout.tla_links.offset + layout.tla_links.size, layout.committed_size);
        EXPECT_LE(layout.committed_size, layout.tlas.offset);
        EXPECT_TRUE(is_aligned(layout.rcas[0].regions.offset, intpow2(options.rca.max_chunk_size_log2)));
        EXPECT_GE(layout.alignment, intpow2(options.rca.max_chunk_size_log2));
        EXPECT_EQ(layout.rcas[1].regions.size != 0, options.rca_huge.enabled);
        EXPECT_EQ(layout.rcas[0].shadow.size != 0, options.diagnostics.alloc_shadow);
        EXPECT_EQ(layout.rcas[0].owners.size != 0, options.diagnostics.chunk_shadow);
    }
}

TEST_P(AllocatorTest, Create) {
    AllocatorOptions options = with_diagnostics(small_options(GetParam()));
    TestAllocator test{options};
    AllocatorView view = test.view;
    ASSERT_TRUE(view.rca(RcaKind::Main));
    ASSERT_TRUE(view.rca(RcaKind::Huge));
    EXPECT_EQ(view.rca(RcaKind::Main).num_regions(), 8u);
    EXPECT_EQ(view.limits().size_cutoff, 1u << 12);
    EXPECT_EQ(view.limits().max_alignment, 1u << 12);
    for (uint64 max_size : view.limits().max_alloc_size) {
        EXPECT_EQ(max_size, 1u << 21);
    }
    AllocatorStats stats = view.stats();
    EXPECT_EQ(stats.rca.num_regions, 8u);
    EXPECT_EQ(stats.rca_huge.num_regions, 1u);
    EXPECT_EQ(used_chunks(stats), 0u);
    EXPECT_EQ(occupied_tlas(stats) + stats.tlas.free, 0u);
}

TEST_P(AllocatorTest, CreateWithDefaults) {
    AllocatorOptions options;
    options.allocator.heap_sharing = GetParam();
    TestAllocator test{options};
    const bool huge = options.rca_huge.enabled;
    const uint64 max_huge_size = huge ? intpow2(options.rca_huge.config.max_chunk_size_log2) : 0;
    EXPECT_EQ(!!test.view.rca(RcaKind::Huge), huge);
    EXPECT_EQ(test.view.limits().max_alloc_size[(uint32)ArenaCategory::General], intpow2(options.rca.max_chunk_size_log2));
    EXPECT_EQ(test.view.limits().max_alloc_size[(uint32)ArenaCategory::Huge], max_huge_size);
    EXPECT_EQ(test.view.stats().rca_huge.num_regions != 0, huge);
    TlaUser user = test.user();
    void* ptr = user.allocate(1000);
    ASSERT_NE(ptr, nullptr);
    std::memset(ptr, 1, 1000);
    user.deallocate(ptr, 1000);
    EXPECT_EQ(user.allocate(max_huge_size + 1, 16, ArenaCategory::Huge), nullptr);
}

TEST(Allocator, AllowedRequests) {
    AllocatorOptions options = small_options();
    options.rca_huge.enabled = false;
    TestAllocator test{options};
    const AllocatorLimits& limits = test.view.limits();
    EXPECT_TRUE(limits.allow(ArenaCategory::General, 1, 1));
    EXPECT_TRUE(limits.allow(ArenaCategory::LongTerm, 1 << 21, 1 << 12));
    EXPECT_FALSE(limits.allow(ArenaCategory::General, (1 << 21) + 1, 16));
    EXPECT_FALSE(limits.allow(ArenaCategory::General, 16, 1 << 13));
    EXPECT_FALSE(limits.allow(ArenaCategory::General, 16, 0));
    EXPECT_FALSE(limits.allow(ArenaCategory::General, 16, 48));
    EXPECT_FALSE(limits.allow(ArenaCategory::Huge, 1, 16));
}

TEST(Allocator, BatchLayout) {
    AllocatorOptions options = small_options();
    options.rca_huge.enabled = false;
    TestAllocator test{options};
    const AllocatorLimits& limits = test.view.limits();
    auto layout = [&](uint64 count, uint64 size, uint64 alignment) {
        return limits.batch_layout(ArenaCategory::General, count, size, alignment);
    };

    BatchLayout batch = layout(10, 100, 16);
    EXPECT_TRUE(batch.count == 10 && batch.size == 100 && batch.stride == 128 && batch.total_size() == 9 * 128 + 100);
    EXPECT_EQ(layout(10, 0, 1).size, 1u);
    EXPECT_EQ(layout(10, 0, 1).stride, 32u);
    EXPECT_EQ(layout(10, 100, 4096).stride, 4096u);
    EXPECT_EQ(layout(10, 4097, 4096).stride, 8192u);

    EXPECT_FALSE(layout(0, 100, 16));
    EXPECT_FALSE(layout(1, 100, 0));
    EXPECT_FALSE(layout(1, 100, 48));
    EXPECT_FALSE(layout(1, 100, 1 << 13));
    EXPECT_FALSE(limits.batch_layout(ArenaCategory::Huge, 1, 1, 16));

    constexpr uint64 max_size = 1 << 21;
    for (uint64 alignment = 1; alignment <= 4096; alignment *= 2) {
        for (uint64 size : {0ul, 1ul, 32ul, 33ul, 100ul, 4096ul, 4097ul, 700000ul, max_size - 1, max_size}) {
            // pieces are placed one by one
            const uint64 used_size = std::max<uint64>(size, 1);
            uint64 max_count = 0;
            for (uint64 end = 0; end + used_size <= max_size; max_count++) {
                end = align(end + used_size, std::max<uint64>(alignment, 32));
            }
            for (uint64 count : {uint64{1}, max_count - 1, max_count}) {
                EXPECT_EQ((bool)layout(count, size, alignment), count != 0) << count << " " << size << " " << alignment;
            }
            EXPECT_FALSE(layout(max_count + 1, size, alignment)) << size << " " << alignment;
        }
    }

    // the product of the count and the size, or of the count and the stride, does not fit into 64 bits
    for (uint64 factor_log2 = 0; factor_log2 < 64; factor_log2++) {
        for (int64 delta : {-1, 0, 1}) {
            uint64 factor = (uint64{1} << factor_log2) + delta;
            for (uint64 other : {(uint64{1} << (63 - factor_log2)) * 2, ~uint64{} / std::max<uint64>(factor, 1), ~uint64{}}) {
                EXPECT_FALSE(layout(factor, std::max(other, max_size + 1), 16)) << factor;
                EXPECT_FALSE(layout(std::max(other, max_size + 1), factor, 16)) << factor;
            }
        }
    }
}

TEST(Allocator, InvalidOptionsAreReplaced) {
    AllocatorOptions options;
    options.rca.max_chunk_size_log2 = 40;
    options.reclaim.dead_period = 0;
    testing::internal::CaptureStderr();
    TestAllocator test{options};
    std::string output = testing::internal::GetCapturedStderr();
    EXPECT_NE(output.find("[rca]"), std::string::npos);
    EXPECT_NE(output.find("[reclaim]"), std::string::npos);
    EXPECT_EQ(test.view.allocator->options.rca.max_chunk_size_log2, AllocatorOptions{}.rca.max_chunk_size_log2);
    EXPECT_EQ(test.view.allocator->options.reclaim.dead_period, AllocatorOptions{}.reclaim.dead_period);
}

TEST(Allocator, NotEnoughAddressSpace) {
    AllocatorOptions options;
    options.rca.region_size_log2 = conf_max_region_size_log2;
    options.rca.min_chunk_size_log2 = 23;
    options.rca.max_chunk_size_log2 = 30;
    options.rca_huge = {.enabled = true, .config = options.rca};
    // an area of two rcas with 8 regions each, all of them together take twice as much as there is
    const uint64 num_areas = intpow2(48 - (conf_max_region_size_log2 + 4));
    std::vector<AllocatorView> views;
    for (uint64 i = 0; i < num_areas; i++) {
        views.push_back(AllocatorView::create(options));
    }
    EXPECT_FALSE(views.back());
    for (AllocatorView view : views) {
        if (view) {
            view.destroy();
        }
    }
}

TEST_P(AllocatorTest, FindRca) {
    TestAllocator test{small_options(GetParam())};
    TlaUser user = test.user();
    void* main = user.allocate(100);
    void* huge = user.allocate(100, 16, ArenaCategory::Huge);
    ASSERT_TRUE(main && huge);
    Allocator* allocator = test.view.allocator;
    EXPECT_EQ(test.view.find_rca(main).rca, &allocator->rcas[0]);
    EXPECT_EQ(test.view.find_rca(huge).rca, &allocator->rcas[1]);
    for (void* foreign : {(void*)nullptr, (void*)allocator, (void*)&allocator, (void*)~uint64{}, (void*)user.view.tla}) {
        EXPECT_FALSE(test.view.find_rca(foreign));
    }
    EXPECT_FALSE(test.view.abandoned(main));
}

TEST_P(AllocatorTest, StatsSumTlas) {
    TestAllocator test{small_options(GetParam())};
    TlaUser first = test.user();
    TlaUser second = test.user();
    ASSERT_TRUE(first.allocate(100) && second.allocate(100) && second.allocate(100, 16, ArenaCategory::ShortTerm));
    ASSERT_TRUE(second.allocate(100, 16, ArenaCategory::Huge));
    void* large = first.allocate(1 << 20);
    ASSERT_NE(large, nullptr);
    AllocatorStats stats = test.stats();
    EXPECT_EQ(stats.tlas.alive, 2u);
    EXPECT_EQ(stats.chunks[(uint32)ArenaCategory::General].count, 3u);
    EXPECT_EQ(stats.chunks[(uint32)ArenaCategory::General].bytes, (2u << 14) + (1u << 20));
    EXPECT_EQ(stats.chunks[(uint32)ArenaCategory::ShortTerm].count, 1u);
    EXPECT_EQ(stats.chunks[(uint32)ArenaCategory::LongTerm].count, 0u);
    EXPECT_EQ(stats.chunks[(uint32)ArenaCategory::Huge].bytes, 1u << 21);
    EXPECT_EQ(used_chunks(stats.rca), 4u);
    EXPECT_EQ(used_chunks(stats.rca_huge), 1u);
}

// Memory of arenas is poisoned. If the address range is used by somebody else later, it must be accessible.
TEST_P(AllocatorTest, AreaIsNotPoisonedAfterDestroy) {
    void* ptr;
    {
        TestAllocator test{small_options(GetParam())};
        TlaUser user = test.user();
        ptr = user.allocate(1 << 15);
        user.deallocate(ptr, 1 << 15);
        user.release_idle();
    }
    void* page = (void*)align_down((uintptr)ptr, vmem_page_size());
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE;
    ASSERT_EQ(mmap(page, vmem_page_size(), PROT_READ | PROT_WRITE, flags, -1, 0), page);
    volatile char* data = (volatile char*)page;
    for (uint64 i = 0; i < vmem_page_size(); i++) {
        data[i] = 1;
    }
    munmap(page, vmem_page_size());
}
