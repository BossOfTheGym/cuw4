#include "cuw4/alloc/tla_view.hpp"

#include <atomic>
#include <cstring>
#include <ostream>
#include <random>
#include <vector>

#include <gtest/gtest.h>

#include "common/allocators.hpp"
#include "common/checks.hpp"
#include "common/threads.hpp"

using namespace cuw4;

namespace {
    using enum ArenaCategory;

    constexpr uint64 max_chunk = 1 << 21;

    struct TestConfig {
        HeapSharing sharing;
        bool diagnostics;
    };

    void PrintTo(const TestConfig& config, std::ostream* out) {
        *out << (config.sharing == HeapSharing::Private ? "private" : "shared") << (config.diagnostics ? "_diagnostics" : "");
    }

    struct TlaView : testing::TestWithParam<TestConfig> {
        static AllocatorOptions options() {
            AllocatorOptions options = small_options(GetParam().sharing);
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
    TestConfig{HeapSharing::Shared, false}, TestConfig{HeapSharing::Shared, true}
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
    EXPECT_EQ(arena_type(test.view, user.allocate(1024, 1024)).kind, ArenaKind::Small);
    EXPECT_EQ(arena_type(test.view, user.allocate(1025, 16)).kind, ArenaKind::Large);
    EXPECT_EQ(arena_type(test.view, user.allocate(16, 2048)).kind, ArenaKind::Large);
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
    // even a small request of another category takes it
    void* third = user.allocate(1, 16, LongTerm);
    EXPECT_EQ(third, second);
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
    // only empty current arenas and cached chunks are left
    EXPECT_LE(chunks(owner.view.stats(), General).count, 1u);
    EXPECT_LE(chunks(owner.view.stats(), ShortTerm).count, 1u);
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
    for (uint64 size : {100ul, 5000ul}) {
        void* ptr = user.allocate(size);
        void* freed = user.allocate(size);
        user.deallocate(freed, size);
        for (TlaUser* who : {&user, &other}) {
            EXPECT_DEATH(who->deallocate(freed, size), "double free");
            EXPECT_DEATH(who->deallocate(ptr, size - 1), "size mismatch");
            EXPECT_DEATH(who->deallocate(advance_ptr(ptr, 16), 16), "invalid free");
        }
        user.deallocate(ptr, size);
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
TEST(TlaViewDiagnostics, RecordsOfPreviousUsers) {
    for (HeapSharing sharing : {HeapSharing::Private, HeapSharing::Shared}) {
        for (bool retain : {false, true}) {
            AllocatorOptions options = with_diagnostics(small_options(sharing));
            options.rca = {
                .region_size_log2 = 21,
                .min_chunk_size_log2 = 21,
                .max_chunk_size_log2 = 21,
                .splits_log2 = 0,
                .page_size_log2 = 12,
                .retain = retain,
            };
            TestAllocator test{options}; // there is only one chunk
            TlaUser users[] = {test.user(), test.user()};
            void* chunk = nullptr;
            for (uint64 size : {32, 100, 5000, 64, 100000, 33}) {
                for (uint i = 0; i < 2; i++) {
                    std::vector<void*> allocated;
                    while (void* ptr = users[i].allocate(size, 16, size % 3 ? General : LongTerm)) {
                        allocated.push_back(ptr);
                    }
                    ASSERT_GE(allocated.size(), max_chunk / align(size, 32));
                    chunk = chunk ? chunk : allocated[0];
                    ASSERT_EQ(allocated[0], chunk);
                    for (uint64 j = 0; j < allocated.size(); j++) {
                        users[j % 2].deallocate(allocated[j], size);
                    }
                    expect_everything_returned(test, {users[0], users[1]});
                }
            }
        }
    }
}

// Threads free memory while its owner gives chunks back as soon as possible: a thread that touches the table after the memory is given back
// changes the record of another allocation or crashes.
TEST(TlaViewDiagnostics, ChunksDisappearAfterRemoteFrees) {
    constexpr uint num_freeing = 3;
    constexpr uint64 num_allocations = 60000;
    AllocatorOptions options = with_diagnostics(small_options());
    options.allocator.max_cached_chunk_size_log2 = 0;
    options.reclaim.retired_period = 1;
    TestAllocator test{options};
    std::atomic<uint64*> slots[8]{}; // the size is stored at the beginning of an allocation
    std::atomic<bool> done = false;
    run_threads(num_freeing + 1, [&](uint thread) {
        if (thread < num_freeing) {
            TlaMemoryView nobody{test.view.allocator, nullptr};
            for (bool stop = false; !stop;) {
                stop = done.load(std::memory_order_acquire);
                for (auto& slot : slots) {
                    if (uint64* ptr = slot.exchange(nullptr, std::memory_order_acquire)) {
                        nobody.deallocate(ptr, *ptr, 16);
                    }
                }
            }
            return;
        }
        TlaUser user = test.mortal_user();
        std::minstd_rand random{1};
        for (uint64 i = 0; i < num_allocations; i++) {
            uint64 size = 8 + random() % 8192;
            auto* ptr = (uint64*)user.allocate(size);
            ASSERT_NE(ptr, nullptr);
            *ptr = size;
            auto& slot = slots[random() % std::size(slots)];
            if (slot.load(std::memory_order_relaxed)) {
                user.deallocate(ptr, size);
            } else {
                slot.store(ptr, std::memory_order_release);
            }
        }
        done.store(true, std::memory_order_release);
    });
    test.cleanup_all();
    EXPECT_EQ(used_chunks(test.stats()), 0u);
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
