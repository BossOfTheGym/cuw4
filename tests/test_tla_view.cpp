#include "cuw4/alloc/tla_view.hpp"

#include <algorithm>
#include <cstring>
#include <ostream>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "common/allocators.hpp"
#include "common/checks.hpp"

using namespace cuw4;

namespace {
    using enum ArenaCategory;

    constexpr uint64 max_chunk = 1 << 21;

    // what serves requests that are not too big for segments
    constexpr ArenaKind segment_kind(ArenaCategory category) {
        return uses_pools(category) ? ArenaKind::Pool : ArenaKind::Segment;
    }

    struct TestConfig {
        HeapSharing sharing;
        bool diagnostics;
        bool segments = true; // pools and arenas in segments
    };

    void PrintTo(const TestConfig& config, std::ostream* out) {
        *out << (config.sharing == HeapSharing::Private ? "private" : "shared") << (config.diagnostics ? "_diagnostics" : "")
             << (config.segments ? "" : "_arenas");
    }

    struct TlaView : testing::TestWithParam<TestConfig> {
        static AllocatorOptions options() {
            AllocatorOptions options = small_options(GetParam().sharing);
            if (!GetParam().segments) {
                options.pool = {};
                options.segment_arena = {};
            }
            return GetParam().diagnostics ? with_diagnostics(options) : options;
        }
    };

    const AmountStats& chunks(const ThreadStats& stats, ArenaCategory category) {
        return stats.memory.chunks[(uint32)category];
    }

    const AmountStats& cached_chunks(const ThreadStats& stats, RcaKind kind = RcaKind::Main) {
        return stats.memory.cached_chunks[(uint32)kind];
    }

    ArenaType arena_type(AllocatorView view, void* ptr) {
        return ArenaType::from_raw(((ChunkHeader*)view.find_rca(ptr).locate(ptr).handle.ptr)->type());
    }

    void* chunk_memory(AllocatorView view, void* ptr) {
        return view.find_rca(ptr).locate(ptr).memory;
    }

    uint64 chunk_size(AllocatorView view, void* ptr) {
        return view.find_rca(ptr).locate(ptr).size;
    }

    // everything has been freed
    void expect_everything_returned(TestAllocator& test, std::vector<TlaUser> users) {
        for (TlaUser& user : users) {
            user.reclaim();
            user.release_idle();
            EXPECT_TRUE(user.tla().empty());
            ThreadStats stats = user.view.stats();
            EXPECT_EQ(stats.memory.postponed_arenas, 0u);
            EXPECT_EQ(cached_chunks(stats).bytes, 0u);
            EXPECT_EQ(cached_chunks(stats, RcaKind::Huge).bytes, 0u);
        }
        EXPECT_EQ(used_chunks(test.stats()), 0u);
    }
}

INSTANTIATE_TEST_SUITE_P(Config, TlaView, testing::Values(
    TestConfig{HeapSharing::Private, false}, TestConfig{HeapSharing::Private, true},
    TestConfig{HeapSharing::Shared, false}, TestConfig{HeapSharing::Shared, true},
    TestConfig{HeapSharing::Private, false, false}, TestConfig{HeapSharing::Private, true, false},
    TestConfig{HeapSharing::Shared, false, false}, TestConfig{HeapSharing::Shared, true, false}
));

TEST_P(TlaView, AnySizeAndAlignment) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    for (ArenaCategory category : {General, ShortTerm, LongTerm, Huge}) {
        for (uint64 alignment = 1; alignment <= 4096; alignment *= 2) {
            for (uint64 size : {0ul, 1ul, 32ul, 33ul, 4095ul, 4096ul, 4097ul, 100000ul, max_chunk - 1, max_chunk}) {
                void* ptr = user.allocate(size, alignment, category);
                ASSERT_NE(ptr, nullptr) << size << " " << alignment;
                ASSERT_TRUE(is_aligned(ptr, alignment < 32 ? 32 : alignment));
                std::memset(ptr, 0xAB, size);
                EXPECT_EQ(arena_type(test.view, ptr).category, category);
                user.deallocate(ptr, size, alignment);
            }
        }
    }
    expect_everything_returned(test, {user});
}

TEST_P(TlaView, OutOfLimits) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    for (ArenaCategory category : {General, Huge}) {
        EXPECT_EQ(user.allocate(max_chunk + 1, 16, category), nullptr);
        EXPECT_EQ(user.allocate(~uint64{}, 4096, category), nullptr);
        EXPECT_EQ(user.allocate(16, 8192, category), nullptr);
        EXPECT_EQ(user.allocate(16, 0, category), nullptr);
        EXPECT_EQ(user.allocate(16, 48, category), nullptr);
        EXPECT_EQ(user.allocate(16, uint64{1} << 63, category), nullptr);
    }
    EXPECT_EQ(used_chunks(test.stats()), 0u);
    EXPECT_EQ(user.view.stats().operations.allocated.count, 0u);
}

// Sizes of pools go beyond the limit of the alignment.
TEST_P(TlaView, LowMaxAlignment) {
    AllocatorOptions limited = options();
    limited.allocator.max_alignment_log2 = 8;
    TestAllocator test{limited};
    TlaUser user = test.user();
    for (ArenaCategory category : {General, ShortTerm, LongTerm}) {
        for (uint64 size : {0ul, 1ul, 200ul, 256ul, 300ul, 512ul, 4096ul, 5000ul}) {
            for (uint64 alignment = 1; alignment <= 256; alignment *= 2) {
                void* ptr = user.allocate(size, alignment, category);
                ASSERT_NE(ptr, nullptr) << size << " " << alignment;
                ASSERT_TRUE(is_aligned(ptr, alignment < 32 ? 32 : alignment));
                user.deallocate(ptr, size, alignment);
            }
            for (uint64 alignment : {0, 48, 255, 257, 512, 1024, 4096}) {
                EXPECT_EQ(user.allocate(size, alignment, category), nullptr) << size << " " << alignment;
            }
        }
    }
    expect_everything_returned(test, {user});
}

namespace {
    uint64 batch_stride(uint64 size, uint64 alignment) {
        return align(std::max<uint64>(size, 1), std::max<uint64>(alignment, 32));
    }

    bool filled_with(const void* ptr, uint64 size, uint8 value) {
        auto* data = (const uint8*)ptr;
        return std::all_of(data, data + size, [value](uint8 byte) { return byte == value; });
    }
}

// Pieces are freed in random order by the owner, by another tla and by a thread without a tla.
TEST_P(TlaView, Batch) {
    TestAllocator test{options()};
    TlaUser owner = test.user();
    TlaUser other = test.user();
    TlaMemoryView nobody{test.view.allocator, nullptr};
    std::minstd_rand random{42};
    uint64 num_pieces = 0;
    uint64 num_bytes = 0;
    for (ArenaCategory category : {General, LongTerm, Huge}) {
        for (uint64 alignment = 1; alignment <= 4096; alignment *= 4) {
            for (uint64 size : {0, 1, 32, 33, 1000, 5000, 100000}) {
                for (uint64 count : {1, 2, 3, 100}) {
                    const uint64 stride = batch_stride(size, alignment);
                    // something in the arena is not a batch
                    void* single = owner.allocate(100, 16, category);
                    auto* batch = (char*)owner.allocate_batch(count, size, alignment, category);
                    ASSERT_EQ(batch != nullptr, (count - 1) * stride + size <= max_chunk) << count << " " << size << " " << alignment;
                    void* next = owner.allocate(100, 16, category);
                    ASSERT_TRUE(single && next);
                    std::memset(single, 0xAA, 100);
                    std::memset(next, 0xBB, 100);
                    std::vector<uint64> order(batch ? count : 0);
                    for (uint64 i = 0; i < order.size(); i++) {
                        order[i] = i;
                        ASSERT_TRUE(is_aligned(batch + i * stride, std::max<uint64>(alignment, 32)));
                        std::memset(batch + i * stride, (int)i, size);
                    }
                    EXPECT_TRUE(filled_with(single, 100, 0xAA) && filled_with(next, 100, 0xBB));
                    owner.deallocate(single, 100);
                    std::shuffle(order.begin(), order.end(), random);
                    for (uint64 i : order) {
                        ASSERT_TRUE(filled_with(batch + i * stride, size, (uint8)i));
                        void* piece = batch + i * stride;
                        switch (random() % 3) {
                            case 0: owner.deallocate(piece, size, alignment); break;
                            case 1: other.deallocate(piece, size, alignment); break;
                            default: nobody.deallocate(piece, size, alignment); break;
                        }
                    }
                    EXPECT_TRUE(filled_with(next, 100, 0xBB));
                    owner.deallocate(next, 100);
                    num_pieces += order.size();
                    num_bytes += order.size() * batch_stride(size, 1);
                }
            }
        }
    }
    ThreadOperationStats stats = owner.view.stats().operations;
    EXPECT_GT(num_pieces, 1000u);
    EXPECT_EQ(stats.allocated.count, num_pieces + 2 * 3 * 7 * 7 * 4);
    EXPECT_EQ(stats.allocated.bytes, num_bytes + 128 * 2 * 3 * 7 * 7 * 4);
    expect_everything_returned(test, {owner, other});
    stats = owner.view.stats().operations;
    EXPECT_EQ(stats.allocated.bytes, stats.freed.bytes + stats.reclaimed.bytes);
}

TEST_P(TlaView, BatchStats) {
    TestAllocator test{options()};
    TlaUser owner = test.user();
    TlaUser other = test.user();
    auto* batch = (char*)owner.allocate_batch(10, 100, 256);
    ASSERT_NE(batch, nullptr);
    EXPECT_EQ(owner.view.stats().operations.allocated.count, 10u);
    EXPECT_EQ(owner.view.stats().operations.allocated.bytes, 1280u);
    EXPECT_EQ(chunks(owner.view.stats(), General).count, 1u);
    for (uint64 i = 0; i < 10; i++) {
        (i < 4 ? owner : other).deallocate(batch + i * 256, 100, 256);
    }
    EXPECT_EQ(owner.view.stats().operations.freed.count, 4u);
    EXPECT_EQ(owner.view.stats().operations.freed.bytes, 512u);
    EXPECT_EQ(other.view.stats().operations.freed_remotely.count, 6u);
    EXPECT_EQ(other.view.stats().operations.freed_remotely.bytes, 768u);
    owner.reclaim();
    EXPECT_EQ(owner.view.stats().operations.reclaimed.bytes, 768u);
    EXPECT_EQ(owner.allocate_batch(0, 100), nullptr);
    EXPECT_EQ(owner.view.stats().operations.allocated.count, 10u);
    expect_everything_returned(test, {owner, other});
}

// The whole batch counts, not one piece: a small arena cannot be asked for more than the smallest chunk.
TEST_P(TlaView, BatchSelectsArenasByWholeSize) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    EXPECT_EQ(arena_type(test.view, user.allocate_batch(128, 32)).kind, ArenaKind::Small);
    EXPECT_EQ(arena_type(test.view, user.allocate_batch(129, 32)).kind, ArenaKind::Large);
}

TEST_P(TlaView, GreatestBatch) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    for (auto [size, alignment] : {std::pair<uint64, uint64>{32, 16}, {1000, 16}, {100, 4096}, {max_chunk, 16}, {max_chunk / 2, 4096}}) {
        const uint64 stride = batch_stride(size, alignment);
        const uint64 max_count = max_chunk / stride;
        EXPECT_EQ(user.allocate_batch(max_count + 1, size, alignment), nullptr);
        auto* batch = (char*)user.allocate_batch(max_count, size, alignment);
        ASSERT_NE(batch, nullptr) << size;
        EXPECT_EQ(chunk_size(test.view, batch), max_chunk);
        std::memset(batch + (max_count - 1) * stride, 1, size);
        for (uint64 i = 0; i < max_count; i++) {
            user.deallocate(batch + i * stride, size, alignment);
        }
        EXPECT_EQ(user.view.stats().operations.allocated.bytes, user.view.stats().operations.freed.bytes);
    }
    for (uint64 count : {uint64{1} << 32, uint64{1} << 58, uint64{1} << 59, uint64{1} << 63, ~uint64{}}) {
        EXPECT_EQ(user.allocate_batch(count, 32), nullptr);
        EXPECT_EQ(user.allocate_batch(count, 33, 4096), nullptr);
        EXPECT_EQ(user.allocate_batch(32, count), nullptr);
        EXPECT_EQ(user.allocate_batch(1, count), nullptr);
        EXPECT_EQ(user.allocate_batch(count, count), nullptr);
    }
    expect_everything_returned(test, {user});
}

TEST(TlaViewOptions, DisabledHugeRca) {
    AllocatorOptions options = small_options();
    options.rca_huge.enabled = false;
    TestAllocator test{options};
    TlaUser user = test.user();
    EXPECT_EQ(user.allocate(16, 16, Huge), nullptr);
    void* ptr = user.allocate(16);
    ASSERT_NE(ptr, nullptr);
    user.deallocate(ptr, 16);
}

// There may be no free huge pages, this is a failure of one allocation only.
TEST(TlaViewOptions, HugeTlbPages) {
    AllocatorOptions options = small_options(HeapSharing::Shared);
    options.rca_huge.config.page_size_log2 = 30;
    options.rca_huge.config.min_chunk_size_log2 = 30;
    options.rca_huge.config.max_chunk_size_log2 = 30;
    options.rca_huge.config.region_size_log2 = 31;
    TestAllocator test{options};
    TlaUser user = test.user();
    auto* huge = (char*)user.allocate(100, 16, Huge);
    if (test.view.rca(RcaKind::Huge).pages() != VMemPages::HugeTlb) {
        ASSERT_NE(huge, nullptr);
    }
    if (huge) {
        huge[0] = 1;
        user.deallocate(huge, 100);
    }
    void* ptr = user.allocate(100);
    ASSERT_NE(ptr, nullptr);
    user.deallocate(ptr, 100);
    expect_everything_returned(test, {user});
}

TEST_P(TlaView, CutoffSelectsArenas) {
    AllocatorOptions options = TlaView::options();
    options.allocator.size_cutoff_log2 = 10;
    TestAllocator test{options};
    TlaUser user = test.user();
    for (ArenaCategory category : {General, ShortTerm, LongTerm, Huge}) {
        const bool segments = GetParam().segments && category != Huge;
        auto kind = [&](uint64 size, uint64 alignment) {
            void* ptr = user.allocate(size, alignment, category);
            EXPECT_TRUE(ptr);
            return arena_type(test.view, ptr).kind;
        };
        EXPECT_EQ(kind(1024, 1024), segments ? segment_kind(category) : ArenaKind::Small);
        EXPECT_EQ(kind(1025, 16), segments ? segment_kind(category) : ArenaKind::Large);
        EXPECT_EQ(kind(16, 2048), segments ? segment_kind(category) : ArenaKind::Large);
        EXPECT_EQ(kind(4096, 4096), segments ? segment_kind(category) : ArenaKind::Large);
        EXPECT_EQ(kind(0, 1), segments ? segment_kind(category) : ArenaKind::Small);
        EXPECT_EQ(kind(4097, 16), ArenaKind::Large);
    }
}

// Sizes that segments have no place for still go to usual arenas of both kinds.
TEST_P(TlaView, CutoffAboveSegments) {
    AllocatorOptions options = TlaView::options();
    options.pool.max_size_log2 = GetParam().segments ? 9 : 0;
    options.segment_arena.max_size_log2 = GetParam().segments ? 9 : 0;
    TestAllocator test{options};
    TlaUser user = test.user();
    for (ArenaCategory category : {General, ShortTerm, LongTerm}) {
        auto kind = [&](uint64 size, uint64 alignment) { return arena_type(test.view, user.allocate(size, alignment, category)).kind; };
        EXPECT_EQ(kind(512, 512), GetParam().segments ? segment_kind(category) : ArenaKind::Small);
        EXPECT_EQ(kind(513, 16), ArenaKind::Small);
        EXPECT_EQ(kind(16, 1024), ArenaKind::Small);
        EXPECT_EQ(kind(4097, 16), ArenaKind::Large);
    }
}

// Segments of pools and segments with arenas have sizes and limits of their own, both are used at the same time.
TEST(TlaViewOptions, SegmentsOfTwoSizes) {
    AllocatorOptions options = with_diagnostics(small_options());
    options.allocator.max_alignment_log2 = 11;
    options.pool = {.max_size_log2 = 9, .segment_size_log2 = 14};
    options.segment_arena = {.max_size_log2 = 10, .segment_size_log2 = 11};
    options.rca.min_chunk_size_log2 = 15;
    TestAllocator test{options};
    TlaUser user = test.user();
    TlaUser other = test.user();
    std::vector<std::pair<void*, uint64>> allocated;
    for (uint i = 0; i < 300; i++) {
        for (ArenaCategory category : {General, ShortTerm, LongTerm}) {
            const uint64 size = 1 + i * 7 % 1200;
            void* ptr = user.allocate(size, 16, category);
            ASSERT_NE(ptr, nullptr);
            const uint64 limit = category == ShortTerm ? 1024 : 512;
            ASSERT_EQ(arena_type(test.view, ptr).kind, size <= limit ? segment_kind(category) : ArenaKind::Small) << size;
            std::memset(ptr, 1, size);
            allocated.push_back({ptr, size});
        }
    }
    // the first allocation of a short-term arena is behind the handle
    EXPECT_EQ(modpow2((uintptr)allocated[1].first, 11), sizeof(FastArena));
    for (uint i = 0; i < allocated.size(); i++) {
        (i % 2 ? user : other).deallocate(allocated[i].first, allocated[i].second);
    }
    expect_everything_returned(test, {user, other});
}

// Pieces of a batch are neighbours whatever their size is, so a batch never comes from a pool. It does not come from a small arena either.
TEST_P(TlaView, BatchBypassesSegments) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    for (ArenaCategory category : {General, ShortTerm, LongTerm, Huge}) {
        for (uint64 count : {1, 2, 10}) {
            auto* batch = (char*)user.allocate_batch(count, 100, 16, category);
            ASSERT_NE(batch, nullptr);
            EXPECT_EQ(arena_type(test.view, batch).kind, ArenaKind::Small);
            for (uint64 i = 0; i < count; i++) {
                user.deallocate(batch + i * 128, 100);
            }
        }
    }
    expect_everything_returned(test, {user});
}

TEST_P(TlaView, Stats) {
    TestAllocator test{options()};
    TlaUser owner = test.user();
    TlaUser other = test.user();
    void* first = owner.allocate(100);
    void* second = owner.allocate(1);
    owner.deallocate(first, 100);
    other.deallocate(second, 1);

    ThreadStats stats = owner.view.stats();
    EXPECT_EQ(stats.operations.allocated.count, 2u);
    EXPECT_EQ(stats.operations.allocated.bytes, 128u + 32u);
    EXPECT_EQ(stats.operations.freed.count, 1u);
    EXPECT_EQ(stats.operations.freed.bytes, 128u);
    EXPECT_EQ(stats.operations.reclaimed.count, 0u);
    EXPECT_EQ(chunks(stats, General).count, 1u);
    EXPECT_EQ(chunks(stats, General).bytes, 1u << 14);
    stats = other.view.stats();
    EXPECT_EQ(stats.operations.freed.count, 0u);
    EXPECT_EQ(stats.operations.freed_remotely.count, 1u);
    EXPECT_EQ(stats.operations.freed_remotely.bytes, 32u);

    EXPECT_EQ(owner.reclaim(), 1u);
    stats = owner.view.stats();
    EXPECT_EQ(stats.operations.reclaimed.count, 1u);
    EXPECT_EQ(stats.operations.reclaimed.bytes, 32u);
    expect_everything_returned(test, {owner, other});
}

TEST_P(TlaView, CurrentArenaIsReused) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    void* ptr = user.allocate(max_chunk, 4096);
    for (uint i = 0; i < 100; i++) {
        user.deallocate(ptr, max_chunk, 4096);
        ASSERT_EQ(user.allocate(max_chunk, 4096), ptr);
    }
    EXPECT_EQ(used_chunks(test.stats()), 1u);
}

TEST_P(TlaView, ChunksGrowWithDemand) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    constexpr uint64 min_chunk = 1 << 14;
    constexpr uint64 total = 8 << 20;
    uint64 previous = 0;
    for (uint64 i = 0; i < total / 4096; i++) {
        void* ptr = user.allocate(4096);
        ASSERT_NE(ptr, nullptr);
        uint64 size = chunk_size(test.view, ptr);
        ASSERT_GE(size, previous);
        // a small part of what the category owns, rounded up to a size of a chunk
        uint64 owned = chunks(user.view.stats(), General).bytes;
        ASSERT_LE(size, std::max(min_chunk, 2 * divpow2(owned, conf_chunk_share_log2)));
        previous = size;
    }
    EXPECT_GE(previous, divpow2(total, conf_chunk_share_log2));
    // as many of the smallest size as there are shares, then at most the same number while the memory doubles
    EXPECT_LE(used_chunks(test.stats()), 4 * intpow2(conf_chunk_share_log2));
    // the request may demand more
    EXPECT_EQ(chunk_size(test.view, user.allocate(max_chunk)), max_chunk);
    // other categories do not depend on it
    EXPECT_EQ(chunk_size(test.view, user.allocate(100, 16, ShortTerm)), 1u << 14);
}

TEST_P(TlaView, CachedChunkIsReused) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    // the second arena is not the current one, so its chunk is released
    void* first = user.allocate(max_chunk / 2, 16);
    void* second = user.allocate(max_chunk / 2, 16);
    user.deallocate(second, max_chunk / 2);
    ThreadStats stats = user.view.stats();
    EXPECT_EQ(cached_chunks(stats).count, 1u);
    EXPECT_EQ(chunks(stats, General).count, 1u);
    EXPECT_EQ(used_chunks(test.stats()), 2u);
    // even a small request of another category takes it, handles of segments are at the beginning if it goes there
    void* third = user.allocate(1, 16, LongTerm);
    EXPECT_EQ(chunk_memory(test.view, third), second);
    EXPECT_EQ(cached_chunks(user.view.stats()).count, 0u);
    EXPECT_EQ(used_chunks(test.stats()), 2u);
    user.deallocate(first, max_chunk / 2);
    user.deallocate(third, 1);
    expect_everything_returned(test, {user});
}

TEST_P(TlaView, CacheLimits) {
    AllocatorOptions options = TlaView::options();
    options.allocator.cache_size_log2 = 19;
    TestAllocator test{options};
    TlaUser user = test.user();
    std::vector<std::pair<void*, uint64>> allocated;
    for (uint64 size : {1ul << 19, 1ul << 19, 1ul << 19, 1ul << 20, 1ul << 20}) {
        // every category owns nothing at the beginning, so the chunks are as small as possible
        allocated.push_back({user.allocate(size, 16, allocated.size() % 2 ? ShortTerm : General), size});
        ASSERT_NE(allocated.back().first, nullptr);
    }
    for (auto [ptr, size] : allocated) {
        user.deallocate(ptr, size);
    }
    ThreadStats stats = user.view.stats();
    EXPECT_LE(cached_chunks(stats).bytes, 1u << 19);
    expect_everything_returned(test, {user});
}

// The cache follows the amount of memory in use: it takes everything until a half is free, then it shrinks.
TEST_P(TlaView, CacheIsProportionalToUsedMemory) {
    AllocatorOptions options = TlaView::options();
    options.allocator.cache_size_log2 = 14;
    TestAllocator test{options};
    TlaUser user = test.user();
    constexpr uint64 size = 1 << 14;
    constexpr uint64 count = 32;
    std::vector<void*> allocated;
    for (uint64 i = 0; i < count; i++) {
        allocated.push_back(user.allocate(size));
        ASSERT_NE(allocated.back(), nullptr);
    }
    ASSERT_EQ(used_chunks(test.stats()), count);

    // the first arena is the current one, it stays in place
    for (uint64 i = 1; i < count; i++) {
        user.deallocate(allocated[i], size);
        ThreadStats stats = user.view.stats();
        uint64 owned = chunks(stats, General).count;
        ASSERT_EQ(owned, count - i);
        ASSERT_EQ(cached_chunks(stats).count, std::min(i, owned)) << i;
        ASSERT_EQ(used_chunks(test.stats()), owned + cached_chunks(stats).count);
    }

    user.deallocate(allocated[0], size);
    expect_everything_returned(test, {user});
}

// Chunks of one rca say nothing about the demand for chunks of the other one.
TEST_P(TlaView, CachesOfRcasAreIndependent) {
    AllocatorOptions options = TlaView::options();
    options.allocator.cache_size_log2 = 19;
    TestAllocator test{options};
    TlaUser user = test.user();
    constexpr uint64 size = 1 << 17;
    constexpr uint64 max_cached = 4;
    auto num_cached = [&] { return cached_chunks(user.view.stats()).count; };
    auto num_cached_huge = [&] { return cached_chunks(user.view.stats(), RcaKind::Huge).count; };

    // much more huge memory is in use than the cache of the main rca may take
    std::vector<void*> huge;
    for (uint32 i = 0; i < 3; i++) {
        huge.push_back(user.allocate(max_chunk, 16, Huge));
        ASSERT_NE(huge.back(), nullptr);
    }
    std::vector<void*> allocated;
    for (uint64 i = 0; i < 2 * max_cached; i++) {
        allocated.push_back(user.allocate(size));
        ASSERT_NE(allocated.back(), nullptr);
    }
    for (void* ptr : allocated) {
        user.deallocate(ptr, size);
    }
    EXPECT_EQ(num_cached(), max_cached);

    // a huge chunk does not fit
    for (void* ptr : huge) {
        user.deallocate(ptr, max_chunk);
        EXPECT_EQ(num_cached(), max_cached);
        EXPECT_EQ(num_cached_huge(), 0u);
    }
    expect_everything_returned(test, {user});
}

TEST_P(TlaView, CacheOfHugeRca) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    void* first = user.allocate(max_chunk, 16, Huge);
    void* second = user.allocate(max_chunk, 16, Huge);
    void* third = user.allocate(max_chunk, 16, Huge);
    user.deallocate(second, max_chunk);
    EXPECT_EQ(cached_chunks(user.view.stats(), RcaKind::Huge).count, 1u);
    user.deallocate(third, max_chunk);
    EXPECT_EQ(cached_chunks(user.view.stats(), RcaKind::Huge).count, 1u);
    EXPECT_EQ(used_chunks(test.stats().rca_huge), 2u);
    // the other rca has nothing to offer or to take
    void* general = user.allocate(max_chunk);
    EXPECT_EQ(cached_chunks(user.view.stats(), RcaKind::Huge).count, 1u);
    EXPECT_EQ(test.stats().cached_chunks.count, 1u);
    user.deallocate(general, max_chunk);
    user.deallocate(first, max_chunk);
    expect_everything_returned(test, {user});
}

TEST_P(TlaView, BigChunksAreNotCached) {
    AllocatorOptions options = TlaView::options();
    options.allocator.max_cached_chunk_size_log2 = 16;
    TestAllocator test{options};
    TlaUser user = test.user();
    // arenas of the first two are current, so chunks of the others are released
    void* current = user.allocate(1 << 17);
    void* current_huge = user.allocate(max_chunk, 16, Huge);
    void* big = user.allocate(1 << 17);
    void* huge = user.allocate(max_chunk, 16, Huge);
    void* small = user.allocate(1 << 16);
    ASSERT_EQ(used_chunks(test.stats()), 5u);

    user.deallocate(big, 1 << 17);
    EXPECT_EQ(cached_chunks(user.view.stats()).count, 0u);
    EXPECT_EQ(used_chunks(test.stats()), 4u);
    user.deallocate(huge, max_chunk);
    EXPECT_EQ(cached_chunks(user.view.stats(), RcaKind::Huge).count, 0u);
    EXPECT_EQ(used_chunks(test.stats()), 3u);
    // the limit is inclusive
    user.deallocate(small, 1 << 16);
    EXPECT_EQ(cached_chunks(user.view.stats()).bytes, 1u << 16);
    EXPECT_EQ(used_chunks(test.stats()), 3u);

    user.deallocate(current, 1 << 17);
    user.deallocate(current_huge, max_chunk);
    expect_everything_returned(test, {user});
}

TEST_P(TlaView, CacheIsDisabled) {
    AllocatorOptions options = TlaView::options();
    options.allocator.cache_size_log2 = 13;
    TestAllocator test{options};
    TlaUser user = test.user();
    void* first = user.allocate(1 << 14);
    void* second = user.allocate(1 << 14);
    user.deallocate(second, 1 << 14);
    EXPECT_EQ(cached_chunks(user.view.stats()).count, 0u);
    EXPECT_EQ(used_chunks(test.stats()), 1u);
    user.deallocate(first, 1 << 14);
}

// If there are no chunks of the preferred size any other suitable size is used.
TEST_P(TlaView, OtherSizesAreUsedWhenRegionIsExhausted) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    uint64 num_chunks[8]{};
    uint64 total = 0;
    while (void* ptr = user.allocate(1 << 14)) {
        num_chunks[intlog2(chunk_size(test.view, ptr)) - 14]++;
        total += 1 << 14;
    }
    for (uint64 num : num_chunks) {
        EXPECT_GT(num, 0u);
    }
    // the whole rca is used
    EXPECT_EQ(total, 8u << 24);
    AllocatorStats stats = test.stats();
    for (uint32 region = 0; region < stats.rca.num_regions; region++) {
        EXPECT_EQ(stats.rca.regions[region].used, stats.rca.regions[region].total) << region;
    }
}

TEST_P(TlaView, ExhaustionIsNotFatal) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    TlaUser other = test.user();
    for (ArenaCategory category : {General, Huge}) {
        const uint64 limit = category == Huge ? 4 : 8;
        std::vector<void*> allocated;
        while (void* ptr = user.allocate(max_chunk, 16, category)) {
            allocated.push_back(ptr);
        }
        ASSERT_EQ(allocated.size(), limit);
        EXPECT_EQ(other.allocate(max_chunk, 16, category), nullptr);

        // freed by the owner
        user.deallocate(allocated.back(), max_chunk);
        void* ptr = user.allocate(max_chunk, 16, category);
        EXPECT_NE(ptr, nullptr);
        allocated.back() = ptr;

        // freed by another thread
        other.deallocate(allocated.front(), max_chunk);
        ptr = user.allocate(max_chunk, 16, category);
        EXPECT_NE(ptr, nullptr);
        allocated.front() = ptr;
        for (void* ptr : allocated) {
            user.deallocate(ptr, max_chunk);
        }
        user.release_idle();
    }
    expect_everything_returned(test, {user, other});
}

// The last chunk is kept as an empty arena by another category.
TEST_P(TlaView, IdleArenaOfAnotherCategoryIsGivenUp) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    void* idle = user.allocate(max_chunk, 16, LongTerm);
    std::vector<void*> allocated;
    while (void* ptr = user.allocate(max_chunk)) {
        allocated.push_back(ptr);
    }
    ASSERT_EQ(allocated.size(), 7u);
    user.deallocate(idle, max_chunk);
    void* ptr = user.allocate(max_chunk);
    EXPECT_EQ(ptr, idle);
    EXPECT_EQ(chunks(user.view.stats(), LongTerm).count, 0u);
}

TEST_P(TlaView, EmptyArenaIsReplacedByBiggerOne) {
    TestAllocator test{options()};
    TlaUser user = test.user();
    for (uint64 size = (1 << 14) - 16; size <= max_chunk; size *= 2) {
        void* ptr = user.allocate(size);
        ASSERT_NE(ptr, nullptr);
        user.deallocate(ptr, size);
        EXPECT_EQ(chunks(user.view.stats(), General).count, 1u) << size;
    }
    expect_everything_returned(test, {user});
}

TEST_P(TlaView, RemoteFree) {
    TestAllocator test{options()};
    TlaUser owner = test.user();
    TlaUser other = test.user();
    TlaUser nobody{{test.view.allocator, nullptr}};
    std::vector<void*> small;
    std::vector<void*> large;
    for (uint i = 0; i < 100; i++) {
        small.push_back(owner.allocate(1000, 64, ShortTerm));
        large.push_back(owner.allocate(50000, 4096));
        ASSERT_TRUE(small.back() && large.back());
    }
    for (uint i = 0; i < 100; i++) {
        TlaMemoryView view = i % 2 ? other.view : nobody.view;
        TlaOperationScope scope{view.tla};
        view.deallocate(small[i], 1000, 64);
        view.deallocate(large[i], 50000, 4096);
    }
    EXPECT_TRUE(other.tla().empty());
    EXPECT_EQ(other.view.stats().operations.freed_remotely.count, 100u);
    EXPECT_FALSE(owner.tla().empty());
    owner.reclaim();
    // Only empty current arenas and cached chunks are left. If short-term arenas are in segments, one empty chunk is kept besides the one of
    // the current arena.
    EXPECT_LE(chunks(owner.view.stats(), General).count, 1u);
    EXPECT_LE(chunks(owner.view.stats(), ShortTerm).count, GetParam().segments ? 2u : 1u);
    ThreadOperationStats stats = owner.view.stats().operations;
    EXPECT_EQ(stats.reclaimed.bytes, stats.allocated.bytes);
    expect_everything_returned(test, {owner, other});
}

TEST_P(TlaView, ReclaimIsLimited) {
    AllocatorOptions options = TlaView::options();
    options.reclaim.retired_period = 1000;
    TestAllocator test{options};
    TlaUser owner = test.user();
    TlaUser other = test.user();
    std::vector<void*> allocated;
    for (uint i = 0; i < 7; i++) {
        allocated.push_back(owner.allocate(max_chunk));
        ASSERT_NE(allocated.back(), nullptr);
    }
    for (uint i = 0; i < 5; i++) {
        other.deallocate(allocated[i], max_chunk);
    }
    EXPECT_EQ(owner.reclaim(2), 2u);
    EXPECT_EQ(owner.view.stats().memory.postponed_arenas, 3u);
    // retired meanwhile, wait for their turn in the root
    other.deallocate(allocated[5], max_chunk);
    other.deallocate(allocated[6], max_chunk);
    EXPECT_EQ(owner.reclaim(0), 0u);
    EXPECT_EQ(owner.reclaim(2), 2u);
    EXPECT_EQ(owner.view.stats().memory.postponed_arenas, 1u);
    EXPECT_EQ(owner.reclaim(2), 2u);
    EXPECT_EQ(owner.view.stats().memory.postponed_arenas, 1u);
    EXPECT_EQ(owner.reclaim(2), 1u);
    EXPECT_EQ(owner.reclaim(2), 0u);
    EXPECT_EQ(owner.view.stats().operations.reclaimed.count, 7u);
    expect_everything_returned(test, {owner, other});
}

namespace {
    // small_options, both ways to free
    struct TlaViewSegments : testing::TestWithParam<bool> {
        void deallocate(TlaUser& owner, TlaUser& other, void* ptr, uint64 size) {
            if (GetParam()) {
                other.deallocate(ptr, size);
                owner.reclaim();
            } else {
                owner.deallocate(ptr, size);
            }
        }
    };
}

INSTANTIATE_TEST_SUITE_P(Remote, TlaViewSegments, testing::Bool());

// This is what pools are for: a chunk is used again while its neighbours live.
TEST_P(TlaViewSegments, SingleChunkIsReused) {
    TestAllocator test{with_diagnostics(small_options())};
    TlaUser owner = test.user();
    TlaUser other = test.user();
    for (ArenaCategory category : {General, LongTerm}) {
        for (uint64 size : {32, 100, 1000, 4096}) {
            // segments are full
            std::vector<void*> allocated;
            for (uint64 i = 0; i < (1 << 16) / size; i++) {
                allocated.push_back(owner.allocate(size, 16, category));
                ASSERT_NE(allocated.back(), nullptr);
            }
            const uint64 used = used_chunks(test.stats());
            std::vector<void*> freed;
            for (uint64 i = 0; i < allocated.size(); i += 3) {
                freed.push_back(allocated[i]);
                deallocate(owner, other, allocated[i], size);
            }
            // there may have been free chunks before, so not all of them are given out again
            std::vector<void*> again;
            for (uint64 i = 0; i < allocated.size(); i += 3) {
                again.push_back(allocated[i] = owner.allocate(size, 16, category));
            }
            std::sort(freed.begin(), freed.end());
            const auto reused = std::count_if(again.begin(), again.end(), [&](void* ptr) {
                return std::binary_search(freed.begin(), freed.end(), ptr);
            });
            EXPECT_GE((uint64)reused + (1 << 13) / size, freed.size());
            EXPECT_EQ(used_chunks(test.stats()), used);
            for (void* ptr : allocated) {
                deallocate(owner, other, ptr, size);
            }
        }
    }
    expect_everything_returned(test, {owner, other});
}

// Random deaths do not make the owner take more memory: about as many chunks are enough as the live objects need.
TEST_P(TlaViewSegments, FootprintIsBounded) {
    TestAllocator test{small_options()};
    TlaUser owner = test.user();
    TlaUser other = test.user();
    std::minstd_rand random{42};
    constexpr uint64 num_live = 2000;
    std::vector<void*> live;
    for (uint64 i = 0; i < num_live; i++) {
        live.push_back(owner.allocate(200));
    }
    const uint64 before = chunks(owner.view.stats(), General).bytes;
    for (uint64 i = 0; i < 50 * num_live; i++) {
        void*& ptr = live[random() % num_live];
        deallocate(owner, other, ptr, 200);
        ptr = owner.allocate(200);
        ASSERT_NE(ptr, nullptr);
    }
    EXPECT_LE(chunks(owner.view.stats(), General).bytes, before + (1 << 15));
    for (void* ptr : live) {
        deallocate(owner, other, ptr, 200);
    }
    expect_everything_returned(test, {owner, other});
}

// Arenas in segments are used again as soon as everything in them is freed. If objects die in the order of their birth hardly more memory is needed than
// they take: a segment at both ends, a chunk that is kept, and what the owner has not reclaimed yet.
TEST_P(TlaViewSegments, EmptySegmentIsReused) {
    TestAllocator test{with_diagnostics(small_options())};
    TlaUser owner = test.user();
    TlaUser other = test.user();
    std::minstd_rand random{42};
    constexpr uint64 num_live = 500;
    std::vector<std::pair<void*, uint64>> live(num_live);
    for (uint64 i = 0; i < 100 * num_live; i++) {
        auto& [ptr, size] = live[i % num_live];
        if (ptr) {
            deallocate(owner, other, ptr, size);
        }
        size = 1 + random() % 400;
        ptr = owner.allocate(size, 16, ShortTerm);
        ASSERT_NE(ptr, nullptr);
        ASSERT_LE(chunks(owner.view.stats(), ShortTerm).bytes, 200 * num_live + (6 << 14));
    }
    for (auto [ptr, size] : live) {
        deallocate(owner, other, ptr, size);
    }
    expect_everything_returned(test, {owner, other});
}

// Empty segments of other sizes and categories are given up before the allocation fails.
TEST_P(TlaViewSegments, IdleSegmentsAreGivenUp) {
    TestAllocator test{small_options()};
    TlaUser owner = test.user();
    TlaUser other = test.user();
    for (uint64 size : {32, 100, 1000, 3000}) {
        for (ArenaCategory category : {General, ShortTerm, LongTerm}) {
            void* ptr = owner.allocate(size, 16, category);
            ASSERT_NE(ptr, nullptr);
            deallocate(owner, other, ptr, size);
        }
    }
    uint64 count = 0;
    while (owner.allocate(max_chunk, 16, ShortTerm)) {
        count++;
    }
    EXPECT_EQ(count, 8u);
}

// The tla of a dead thread goes to another one together with its segments.
TEST_P(TlaViewSegments, Adoption) {
    AllocatorOptions options = with_diagnostics(small_options());
    options.allocator.max_threads = 1;
    TestAllocator test{options};
    std::vector<std::pair<void*, uint64>> allocated;
    ThreadLocalAllocator* first = nullptr;
    std::thread{[&] {
        TlaUser user = test.mortal_user();
        first = user.view.tla;
        for (uint i = 0; i < 1000; i++) {
            const uint64 size = 1 + i * 4 % 4096;
            allocated.push_back({user.allocate(size, 16, i % 2 ? ShortTerm : General), size});
        }
        test.registry.retire(user.view.tla);
    }}.join();
    TlaMemoryView nobody{test.view.allocator, nullptr};
    for (auto [ptr, size] : allocated) {
        ASSERT_NE(ptr, nullptr);
        const ArenaType type = arena_type(test.view, ptr);
        EXPECT_EQ(type.kind, segment_kind(type.category));
        nobody.deallocate(ptr, size, 16);
    }
    // what the dead thread has not reclaimed is done by a cleanup or by the heir
    if (GetParam()) {
        test.cleanup_all();
        EXPECT_EQ(used_chunks(test.stats()), 0u);
    }
    TlaUser heir = test.user();
    ASSERT_EQ(heir.view.tla, first);
    for (ArenaCategory category : {General, ShortTerm}) {
        void* ptr = heir.allocate(100, 16, category);
        EXPECT_NE(ptr, nullptr);
        heir.deallocate(ptr, 100);
    }
    expect_everything_returned(test, {heir});
}

TEST_P(TlaView, AbandonedMemory) {
    TestAllocator oldest{options()};
    TestAllocator middle{options(), oldest.view.allocator};
    TestAllocator test{options(), middle.view.allocator};
    void* first = oldest.user().allocate(100);
    void* second = middle.user().allocate(100, 16, Huge);
    TlaUser user = test.user();
    user.deallocate(first, 100);
    user.deallocate(second, 100);
    EXPECT_EQ(test.stats().abandoned_frees, 2u);
    EXPECT_EQ(user.view.stats().operations.freed_remotely.count, 0u);
    EXPECT_EQ(oldest.stats().chunks[(uint32)General].count, 1u);
    EXPECT_EQ(middle.stats().chunks[(uint32)Huge].count, 1u);
}

// Death tests use a private heap: a statement that dies in the child would leave its traces in a shared one.
TEST(TlaViewDeathTest, InvalidPointer) {
    TestAllocator test{small_options()};
    TlaUser user = test.user();
    alignas(16) char local[16];
    EXPECT_DEATH(user.deallocate(nullptr, 16), "pointer does not belong to the allocator");
    EXPECT_DEATH(user.deallocate(local, 16), "pointer does not belong to the allocator");
    // the last chunk of the main rca has never been used
    void* unused = advance_ptr(test.view.allocator->rcas[0].regions, (8 << 24) - 16);
    EXPECT_DEATH(user.deallocate(unused, 16), "chunk is not in use");
    void* ptr = user.allocate(100, 64);
    EXPECT_ASSERT(user.deallocate(advance_ptr(ptr, 16), 84, 64), "pointer is not aligned");
}

TEST(TlaViewDeathTest, FreeIntoReleasedChunk) {
    TestAllocator test{small_options()};
    TlaUser user = test.user();
    void* ptr = user.allocate(100);
    user.deallocate(ptr, 100);
    user.release_idle();
    // the handle is poisoned if there is asan
    EXPECT_DEATH(user.deallocate(ptr, 100), "chunk is not in use|use-after-poison");
}

// The handle still belongs to the tla, but it is not a handle of an arena or of a segment pool anymore.
TEST(TlaViewDeathTest, FreeIntoCachedChunk) {
    TestAllocator test{small_options()};
    TlaUser user = test.user();
    TlaUser other = test.user();
    for (ArenaCategory category : {General, ShortTerm}) {
        // the second chunk is released, an arena keeps its current one
        void* first = user.allocate(max_chunk / 2, 16, category);
        void* second = user.allocate(max_chunk / 2, 16, category);
        user.deallocate(second, max_chunk / 2);
        ASSERT_EQ(cached_chunks(user.view.stats()).count, 1u);
        for (TlaUser* who : {&user, &other}) {
            EXPECT_DEATH(who->deallocate(second, max_chunk / 2), "chunk is not in use");
            EXPECT_DEATH(who->deallocate(second, 100), "chunk is not in use");
        }
        user.deallocate(first, max_chunk / 2);
        user.release_idle();
    }
}

// Arenas in segments know neither the beginning nor the size of an allocation, but they know what was never given out.
TEST(TlaViewDeathTest, FreeOutOfArenaInSegment) {
    TestAllocator test{small_options()};
    TlaUser user = test.user();
    TlaUser other = test.user();
    void* ptr = user.allocate(100, 16, ShortTerm);
    EXPECT_DEATH(user.deallocate(ptr, 200), "memory is not allocated from the arena");
    EXPECT_DEATH(user.deallocate(advance_ptr(ptr, 128), 100), "memory is not allocated from the arena");
    // the second segment of the chunk was never used
    for (TlaUser* who : {&user, &other}) {
        EXPECT_DEATH(who->deallocate(advance_ptr(ptr, 1 << 13), 100), "there is no arena at this address");
    }
    // the owner notices the second free, whoever does it
    user.deallocate(ptr, 100);
    EXPECT_DEATH(user.deallocate(ptr, 100), "memory is not allocated from the arena");
    EXPECT_DEATH({
        other.deallocate(ptr, 100);
        user.reclaim();
    }, "more memory is freed than allocated");
}

TEST(TlaViewDeathTest, SizeOfAnotherKind) {
    TestAllocator test{small_options()};
    TlaUser user = test.user();
    TlaUser other = test.user();
    void* pooled = user.allocate(100);
    for (TlaUser* who : {&user, &other}) {
        EXPECT_DEATH(who->deallocate(pooled, 200), "another size or alignment");
        EXPECT_DEATH(who->deallocate(pooled, 5000), "another size or alignment");
        EXPECT_DEATH(who->deallocate(advance_ptr(pooled, 32), 100), "there is no allocation of a pool at this address");
    }
}

TEST(TlaViewDeathTest, Scope) {
    TestAllocator test{small_options()};
    TlaUser user = test.user();
    EXPECT_ASSERT({
        TlaOperationScope scope{user.view.tla};
        TlaOperationScope nested{user.view.tla};
    }, "operation inside of another operation");
    EXPECT_ASSERT((void)user.view.allocate(General, 16, 16), "operation outside of its scope");
    TlaOperationScope nothing{nullptr};
}

TEST(TlaViewDeathTest, Diagnostics) {
    TestAllocator test{with_diagnostics(small_options())};
    TlaUser user = test.user();
    TlaUser other = test.user();
    for (ArenaCategory category : {General, ShortTerm}) {
        for (uint64 size : {100ul, 5000ul}) {
            void* ptr = user.allocate(size, 16, category);
            void* freed = user.allocate(size, 16, category);
            user.deallocate(freed, size);
            for (TlaUser* who : {&user, &other}) {
                EXPECT_DEATH(who->deallocate(freed, size), "double free");
                EXPECT_DEATH(who->deallocate(ptr, size - 1), "size mismatch");
                EXPECT_DEATH(who->deallocate(advance_ptr(ptr, 16), 16), "invalid free");
            }
            user.deallocate(ptr, size);
        }
    }
}

TEST(TlaViewDeathTest, DiagnosticsOfBatch) {
    TestAllocator test{with_diagnostics(small_options())};
    TlaUser user = test.user();
    TlaUser other = test.user();
    // from both kinds of arenas
    for (uint64 count : {5, 100}) {
        auto* batch = (char*)user.allocate_batch(count, 100, 256);
        char* piece = batch + 2 * 256;
        char* freed = batch + 3 * 256;
        other.deallocate(freed, 100, 256);
        for (TlaUser* who : {&user, &other}) {
            EXPECT_DEATH(who->deallocate(freed, 100, 256), "double free");
            EXPECT_DEATH(who->deallocate(piece, 99, 256), "size mismatch");
            EXPECT_DEATH(who->deallocate(piece, 100 + 256, 256), "size mismatch");
            EXPECT_DEATH(who->deallocate(batch, (count - 1) * 256 + 100, 256), "size mismatch");
            EXPECT_DEATH(who->deallocate(piece + 32, 68, 32), "there is no allocation at this address");
            EXPECT_DEATH(who->deallocate(piece + 128, 100, 32), "there is no allocation at this address");
        }
    }
}

TEST(TlaViewDiagnostics, ChunkOwners) {
    TestAllocator test{with_diagnostics(small_options())};
    TlaUser user = test.user();
    void* main = user.allocate(100);
    void* huge = user.allocate(100, 16, Huge);
    auto owner = [&](void* ptr) {
        RegionChunkAllocatorView rca = test.view.find_rca(ptr);
        return rca.chunk_shadow().owner(rca.locate(ptr).location.handle);
    };
    EXPECT_EQ(owner(main), user.view.tla);
    EXPECT_EQ(owner(huge), user.view.tla);
    user.deallocate(main, 100);
    user.deallocate(huge, 100);
    user.release_idle();
    EXPECT_EQ(owner(main), nullptr);
    EXPECT_EQ(owner(huge), nullptr);
}

namespace {
    struct Allocation {
        void* ptr{};
        uint64 size{};
        uint64 alignment{};
        uint8 pattern{};
    };

    bool check_content(const Allocation& allocation) {
        auto* data = (const uint8*)allocation.ptr;
        for (uint64 i = 0; i < allocation.size; i++) {
            if (data[i] != allocation.pattern) {
                return false;
            }
        }
        return true;
    }
}

// A chunk goes from one user to another with records of the previous one: other category, sizes and tla, committed again or retained.
// Segments and big arenas divide the memory in different ways.
TEST(TlaViewDiagnostics, RecordsOfPreviousUsers) {
    struct Config {
        HeapSharing sharing;
        bool retain;
        bool segments;
    };
    for (Config config : {
        Config{HeapSharing::Private, false, true}, Config{HeapSharing::Private, true, true},
        Config{HeapSharing::Private, false, false}, Config{HeapSharing::Private, true, false},
        Config{HeapSharing::Shared, false, true}, Config{HeapSharing::Shared, true, true},
        Config{HeapSharing::Shared, false, false}, Config{HeapSharing::Shared, true, false},
    }) {
        AllocatorOptions options = with_diagnostics(small_options(config.sharing));
        options.rca = {
            .region_size_log2 = 21,
            .min_chunk_size_log2 = 21,
            .max_chunk_size_log2 = 21,
            .splits_log2 = 0,
            .page_size_log2 = 12,
            .retain = config.retain,
        };
        options.pool = config.segments ? options.pool : PoolConfig{};
        options.segment_arena = config.segments ? options.segment_arena : SegmentArenaConfig{};
        TestAllocator test{options}; // there is only one chunk
        TlaUser users[] = {test.user(), test.user()};
        void* chunk = nullptr;
        for (auto [size, category] : {
            std::pair<uint64, ArenaCategory>{32, General}, {100, ShortTerm}, {100, LongTerm}, {5000, General}, {64, ShortTerm},
            {100000, ShortTerm}, {33, ShortTerm}, {33, LongTerm}, {5000, ShortTerm}, {32, ShortTerm},
        }) {
            for (uint i = 0; i < 2; i++) {
                std::vector<void*> allocated;
                while (void* ptr = users[i].allocate(size, 16, category)) {
                    allocated.push_back(ptr);
                }
                const bool fits = test.view.allocator->limits.fits_segments(category, full_size(size, 16));
                ASSERT_EQ(fits, config.segments && size <= 100);
                if (fits && category == ShortTerm) {
                    const uint64 segment_size = intpow2(options.segment_arena.segment_size_log2);
                    ASSERT_EQ(allocated.size(), max_chunk / segment_size * ((segment_size - sizeof(FastArena)) / align(size, 32)));
                } else if (fits) {
                    // all powers of two of these sizes divide a segment, so pools lose only the handles
                    const PoolSize pool_size = test.view.allocator->limits.pool_size(size, 16);
                    const uint64 num_handles = max_chunk >> options.pool.segment_size_log2;
                    ASSERT_EQ(allocated.size(), (max_chunk - num_handles * sizeof(SegmentChunkPool)) / pool_size.size());
                } else {
                    ASSERT_GE(allocated.size(), max_chunk / align(size, 32));
                    ASSERT_EQ(allocated[0], chunk_memory(test.view, allocated[0]));
                }
                chunk = chunk ? chunk : chunk_memory(test.view, allocated[0]);
                ASSERT_EQ(chunk_memory(test.view, allocated[0]), chunk);
                for (uint64 j = 0; j < allocated.size(); j++) {
                    users[j % 2].deallocate(allocated[j], size);
                }
                expect_everything_returned(test, {users[0], users[1]});
            }
        }
    }
}

// Several tlas allocate and free memory of each other in random order. Allocations do not overlap, nothing is lost.
TEST_P(TlaView, RandomOperations) {
    TestAllocator test{options()};
    std::vector<TlaUser> users;
    for (uint i = 0; i < 4; i++) {
        users.push_back(test.user());
    }
    std::minstd_rand random{42};
    std::vector<Allocation> live;
    uint64 num_failed = 0;
    for (uint i = 0; i < 60000; i++) {
        TlaUser& user = users[random() % users.size()];
        // the number of live allocations goes up and down
        bool growing = i / 5000 % 2 == 0;
        if (live.empty() || random() % 8 < (growing ? 5 : 3)) {
            Allocation allocation{
                .size = random() % (uint64{1} << (random() % 100 ? random() % 14 : random() % 21)),
                .alignment = uint64{1} << (random() % 4 ? random() % 5 : random() % 13),
                .pattern = (uint8)random(),
            };
            allocation.ptr = user.allocate(allocation.size, allocation.alignment, (ArenaCategory)(random() % 4));
            if (!allocation.ptr) {
                num_failed++;
                continue;
            }
            ASSERT_TRUE(is_aligned(allocation.ptr, allocation.alignment));
            std::memset(allocation.ptr, allocation.pattern, allocation.size);
            live.push_back(allocation);
        } else {
            std::swap(live[random() % live.size()], live.back());
            ASSERT_TRUE(check_content(live.back())) << "memory is corrupted";
            user.deallocate(live.back().ptr, live.back().size, live.back().alignment);
            live.pop_back();
        }
    }
    EXPECT_LT(num_failed, 6000u);
    for (Allocation& allocation : live) {
        ASSERT_TRUE(check_content(allocation)) << "memory is corrupted";
        users[0].deallocate(allocation.ptr, allocation.size, allocation.alignment);
    }
    ThreadOperationStats total{};
    for (TlaUser& user : users) {
        ThreadOperationStats stats = user.view.stats().operations;
        total.allocated.bytes += stats.allocated.bytes;
        total.freed.bytes += stats.freed.bytes + stats.freed_remotely.bytes;
        total.allocated.count += stats.allocated.count;
        total.freed.count += stats.freed.count + stats.freed_remotely.count;
    }
    EXPECT_EQ(total.allocated.count, total.freed.count);
    EXPECT_EQ(total.allocated.bytes, total.freed.bytes);
    expect_everything_returned(test, users);
}
