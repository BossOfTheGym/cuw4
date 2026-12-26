#include "cuw4/arena/pool_allocator.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ostream>
#include <random>
#include <set>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "common/checks.hpp"
#include "common/segment_pools.hpp"
#include "common/threads.hpp"

using namespace cuw4;

namespace {
    // powers of two up to 4 KiB and half-steps up to 3 KiB
    constexpr PoolConfig sizes{.max_size_log2 = 12, .max_half_size_log2 = 12, .segment_size_log2 = 12};

    constexpr uint64 ranges_size = sizeof(SegmentRanges);
    static_assert(ranges_size == 512);

    // 8 segments of 4 KiB, handles and ranges take 1.5 KiB of the first one
    constexpr SegmentPoolChunkConfig small{.chunk_size_log2 = 15, .segment_size_log2 = 12, .reserved_size = ranges_size};

    // Does what the tla does: gives segment pools to the allocator and takes them back. Memory of a pool that was released is used for
    // the next one.
    struct PoolUser {
        explicit PoolUser(const SegmentPoolChunkConfig& config, uint32 max_chunks = 64) : config{config}, max_chunks{max_chunks} {
            EXPECT_TRUE(view);
        }

        PoolUser(const PoolUser&) = delete;

        ~PoolUser() {
            for (SegmentPoolChunk* chunk : chunks) {
                delete chunk;
            }
        }

        // nullptr if there are too many segment pools
        void* allocate(uint64 size, uint64 alignment = 32) {
            const PoolSize pool_size = sizes.find(size, alignment);
            if (void* ptr = view.allocate(size, pool_size)) {
                return ptr;
            }
            if (unused.empty()) {
                if (chunks.size() == max_chunks) {
                    return nullptr;
                }
                chunks.push_back(new SegmentPoolChunk{&root, config});
                unused.push_back(chunks.back());
            }
            SegmentPoolChunk* chunk = unused.back();
            unused.pop_back();
            chunk->create_pool();
            num_created++;
            return view.allocate_from(&chunk->pool, size, pool_size);
        }

        void deallocate(void* ptr, uint64 size, uint64 alignment = 32) {
            release(view.deallocate(&find(ptr)->pool, ptr, size, sizes.find(size, alignment)));
        }

        // any other thread
        void retire(void* ptr, uint64 size, uint64 alignment = 32) {
            SegmentPoolRoot::retire(find(ptr)->view(), ptr, size, sizes.find(size, alignment));
        }

        // returns bytes
        uint64 reclaim() {
            uint64 bytes = 0;
            RetiredChunks pools = root.reclaim();
            while (ChunkHandle* handle = pools.pop()) {
                PoolAllocatorView::Reclaimed reclaimed = view.reclaim((SegmentPool*)handle);
                CUW4_CHECK(!reclaimed.released || reclaimed.released == (SegmentPool*)handle, "another pool is released");
                bytes += reclaimed.bytes;
                release(reclaimed.released);
            }
            return bytes;
        }

        void release_idle() {
            while (SegmentPool* pool = view.take_idle()) {
                release(pool);
            }
        }

        void release(SegmentPool* pool) {
            if (!pool) {
                return;
            }
            CUW4_CHECK(SegmentPoolView{pool}.empty(), "segment pool that is in use is released");
            for (ListRange range : ((SegmentRanges*)SegmentPoolView{pool}.reserved())->ranges) {
                CUW4_CHECK(!range.head && !range.tail, "segment pool that has segments in lists is released");
            }
            // the next user of the chunk writes over it
            std::memset(SegmentPoolView{pool}.reserved(), 0xff, ranges_size);
            unused.push_back(find(SegmentPoolView{pool}.memory()));
        }

        // chunks never move, but other threads must not see how the vector grows: they need a user with all chunks created
        SegmentPoolChunk* find(const void* ptr) const {
            for (SegmentPoolChunk* chunk : chunks) {
                if (chunk->contains(ptr)) {
                    return chunk;
                }
            }
            CUW4_ABORT("pointer does not belong to any chunk");
        }

        uint64 num_pools() const {
            return chunks.size() - unused.size();
        }

        SegmentChunkPool* segment(const void* ptr) const {
            return find(ptr)->view().segment(ptr);
        }

        PoolAllocator pools;
        PoolAllocatorView view = PoolAllocatorView::create(Memory::from(&pools));
        SegmentPoolRoot root;
        SegmentPoolChunkConfig config;
        uint32 max_chunks{};
        std::vector<SegmentPoolChunk*> chunks;
        std::vector<SegmentPoolChunk*> unused;
        uint64 num_created{};
    };

    template<class T>
    std::set<T*> list_elements(ListEntry* list) {
        std::set<T*> elements;
        for (ListEntry* entry = list_head(list); entry; entry = list_next(list, entry)) {
            EXPECT_TRUE(elements.insert(cuw4_field_to_obj(entry, T, list_entry)).second) << "the list is broken";
        }
        return elements;
    }

    // The list of every size consists of ranges, one per segment pool, and the pools know them.
    void check_ranges(PoolUser& user) {
        for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
            ListEntry* list = &user.pools.segments[i];
            std::set<SegmentPool*> finished;
            for (ListEntry* entry = list_head(list); entry;) {
                auto* segment = cuw4_field_to_obj(entry, SegmentChunkPool, list_entry);
                SegmentPoolChunk* chunk = user.find(segment);
                ASSERT_TRUE(finished.insert(&chunk->pool).second) << "segments of a pool are not next to each other";
                const ListRange range = PoolAllocatorView::range_(segment);
                ASSERT_EQ(range.head, entry);
                ListEntry* last = nullptr;
                for (; entry && chunk->contains(entry); entry = list_next(list, entry)) {
                    last = entry;
                }
                ASSERT_EQ(range.tail, last);
            }
            for (SegmentPoolChunk* chunk : user.chunks) {
                if (std::find(user.unused.begin(), user.unused.end(), chunk) != user.unused.end()) {
                    continue;
                }
                const ListRange range = ((SegmentRanges*)chunk->view().reserved())->ranges[i];
                ASSERT_EQ(!range.empty(), finished.count(&chunk->pool)) << "size " << PoolSize{(uint8)i}.size();
                ASSERT_EQ(!range.head, !range.tail);
            }
        }
    }

    // Every segment and every segment pool is exactly where its state tells, everything is counted.
    void check_state(PoolUser& user, uint64 num_live) {
        PoolAllocator& pools = user.pools;
        std::set<SegmentPool*> open_pools = list_elements<SegmentPool>(&pools.pools);
        std::set<SegmentChunkPool*> open[PoolSize::num_sizes];
        std::set<SegmentChunkPool*> cached;
        uint64 num_cached_chunks = 0;
        for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
            open[i] = list_elements<SegmentChunkPool>(&pools.segments[i]);
            if (SegmentChunkPool* segment = pools.cached_segments[i].segment) {
                cached.insert(segment);
                ASSERT_EQ(SegmentChunkPoolView{segment}.size().index, i);
                ASSERT_EQ(&user.find(SegmentChunkPoolView{segment}.memory())->pool, pools.cached_segments[i].pool);
            }
            if (const CachedChunk& chunk = pools.cached_chunks[i]; chunk.chunk) {
                num_cached_chunks++;
                ASSERT_EQ(user.segment(chunk.chunk), chunk.segment);
                ASSERT_EQ(&user.find(chunk.chunk)->pool, chunk.pool);
                ASSERT_EQ(SegmentChunkPoolView{chunk.segment}.size().index, i);
            }
        }

        uint64 num_chunks = 0;
        uint64 num_open = 0;
        uint64 num_cached = 0;
        uint64 num_open_pools = 0;
        for (SegmentPoolChunk* chunk : user.chunks) {
            if (std::find(user.unused.begin(), user.unused.end(), chunk) != user.unused.end()) {
                ASSERT_FALSE(open_pools.count(&chunk->pool)) << "a released pool is in the list";
                continue;
            }
            SegmentPoolView pool = chunk->view();
            ASSERT_FALSE(pool.empty()) << "an empty pool is not released";
            ASSERT_EQ(open_pools.count(&chunk->pool), !pool.full());
            num_open_pools += !pool.full();
            uint32 num_used = 0;
            for (uint32 i = 0; i < pool.layout().num_segments(); i++) {
                SegmentChunkPoolView segment{(SegmentChunkPool*)chunk->memory + i};
                if (!segment.memory()) {
                    continue;
                }
                num_used++;
                ASSERT_EQ(segment.segment->pool, &chunk->pool);
                num_chunks += segment.num_used();
                num_open += !segment.empty() && !segment.full();
                num_cached += segment.empty();
                ASSERT_EQ(open[segment.size().index].count(segment.segment), !segment.empty() && !segment.full());
                ASSERT_EQ(cached.count(segment.segment), segment.empty());
            }
            ASSERT_EQ(num_used, pool.num_used());
        }
        ASSERT_EQ(num_chunks, num_live + num_cached_chunks);
        ASSERT_EQ(num_cached, cached.size());
        ASSERT_EQ(num_open_pools, open_pools.size());
        for (const std::set<SegmentChunkPool*>& segments : open) {
            num_open -= segments.size();
        }
        ASSERT_EQ(num_open, 0u);
        check_ranges(user);
    }

    void expect_everything_returned(PoolUser& user) {
        user.reclaim();
        user.release_idle();
        check_state(user, 0);
        EXPECT_EQ(user.num_pools(), 0u);
        for (const CachedChunk& cached : user.pools.cached_chunks) {
            EXPECT_EQ(cached.chunk, nullptr);
        }
    }

    // both ways to give memory back
    struct PoolAllocatorTest : testing::TestWithParam<bool> {
        static void free(PoolUser& user, void* ptr, uint64 size) {
            if (GetParam()) {
                user.retire(ptr, size);
                EXPECT_EQ(user.reclaim(), sizes.find(size, 32).size());
            } else {
                user.deallocate(ptr, size);
            }
        }
    };
}

INSTANTIATE_TEST_SUITE_P(Remote, PoolAllocatorTest, testing::Bool());

TEST(PoolAllocator, Create) {
    alignas(PoolAllocator) static char memory[sizeof(PoolAllocator) + 1];
    EXPECT_TRUE(PoolAllocatorView::create({memory, sizeof(PoolAllocator)}));
    EXPECT_FALSE(PoolAllocatorView::create({memory, sizeof(PoolAllocator) - 1}));
    EXPECT_FALSE(PoolAllocatorView::create({memory + 1, sizeof(PoolAllocator)}));
    EXPECT_FALSE(PoolAllocatorView::create({}));

    PoolUser user{small};
    EXPECT_EQ(user.view.allocate(100, sizes.find(100, 32)), nullptr);
    EXPECT_EQ(user.view.take_idle(), nullptr);
}

TEST(PoolAllocator, OwnerGetsItsChunkBack) {
    PoolUser user{small};
    for (uint64 size : {32, 90, 1000, 4096}) {
        void* ptr = user.allocate(size);
        for (uint i = 0; i < 100; i++) {
            user.deallocate(ptr, size);
            check_state(user, 0);
            ASSERT_EQ(user.allocate(size), ptr);
            check_state(user, 1);
        }
        user.deallocate(ptr, size);
    }
    // the last chunks of all four segments are cached, so nothing was released in between
    EXPECT_EQ(user.num_created, 1u);
    expect_everything_returned(user);
}

// Nothing is given out from the handles and from the ranges, the rest is used completely.
TEST(PoolAllocator, Layout) {
    PoolUser user{small, 1};
    std::vector<char*> allocated;
    while (void* ptr = user.allocate(32)) {
        allocated.push_back((char*)ptr);
    }
    SegmentPoolView pool = user.chunks[0]->view();
    EXPECT_EQ((char*)pool.reserved(), user.chunks[0]->memory + 8 * conf_handle_size);
    EXPECT_EQ(std::ranges::min(allocated), (char*)pool.reserved() + ranges_size);
    EXPECT_EQ(allocated.size(), (pool.layout().chunk_size - pool.layout().taken_size()) / 32);
    check_state(user, allocated.size());
}

namespace {
    // Segment pools that have only full segments of 1 KiB chunks: the first one has 2 of them, the others 4.
    struct FullPools {
        static constexpr uint chunks_per_pool = 2 + 7 * 4;

        FullPools(uint num_pools) {
            for (uint i = 0; i < num_pools * chunks_per_pool; i++) {
                allocated.push_back(user.allocate(1024));
            }
            EXPECT_EQ(user.num_pools(), num_pools);
        }

        // any chunk of the segment, the first segment is not used here
        void* chunk(uint pool, uint segment, uint index = 0) const {
            return allocated[pool * chunks_per_pool + 2 + (segment - 1) * 4 + index];
        }

        // as other threads do, so nothing stays in the cache of chunks
        void free(uint pool, uint segment, uint index = 0) {
            user.retire(chunk(pool, segment, index), 1024);
            EXPECT_EQ(user.reclaim(), 1024u);
            num_freed++;
            check_state(user, allocated.size() - num_freed);
        }

        // chunks that were freed are given out in this order
        void expect_order(std::initializer_list<void*> expected) {
            for (void* ptr : expected) {
                ASSERT_EQ(user.allocate(1024), ptr);
                num_freed--;
                check_state(user, allocated.size() - num_freed);
            }
        }

        PoolUser user{small};
        std::vector<void*> allocated;
        uint64 num_freed{};
    };
}

TEST(PoolAllocator, SegmentsOfPoolAreTogether) {
    FullPools pools{3};
    for (auto [pool, segment] : {std::pair{0, 1}, {1, 1}, {0, 2}, {2, 3}, {1, 5}, {0, 7}, {2, 1}}) {
        pools.free(pool, segment);
    }
    // Pools without free segments are hot, so a new range is the first one. Afterwards it stays there, the last segment that came back is the first
    // one of its range.
    pools.expect_order({
        pools.chunk(2, 1), pools.chunk(2, 3), pools.chunk(1, 5), pools.chunk(1, 1), pools.chunk(0, 7), pools.chunk(0, 2), pools.chunk(0, 1)
    });
    // a segment from the middle of a range and the first one of the list
    for (auto [pool, segment] : {std::pair{0, 1}, {0, 2}, {0, 3}, {1, 1}}) {
        pools.free(pool, segment);
    }
    for (uint index : {1, 2, 3}) {
        pools.free(0, 2, index);
    }
    for (uint index : {1, 2, 3}) {
        pools.free(1, 1, index);
    }
    pools.free(2, 1);
    pools.expect_order({pools.chunk(2, 1), pools.chunk(0, 3), pools.chunk(0, 1)});
}

// Hot are pools without free segments and the one new segments are taken from.
TEST(PoolAllocator, RangeOfHotPoolGoesFirst) {
    FullPools pools{3};
    PoolUser& user = pools.user;
    // segments 0 and 1 of the last pool are in use, the others are free
    for (uint i = 0; i < 6; i++) {
        pools.allocated.push_back(user.allocate(1024));
    }
    ASSERT_EQ(user.num_pools(), 4u);
    ASSERT_EQ(list_head(&user.pools.pools), &user.chunks[3]->pool.list_entry);
    pools.free(0, 1);
    pools.free(3, 1);
    pools.free(1, 1);
    pools.expect_order({pools.chunk(1, 1), pools.chunk(3, 1), pools.chunk(0, 1)});

    // two segments of the first pool become empty: one is kept, the other one makes the pool the first in the list of pools
    for (uint segment : {1, 2}) {
        for (uint index : {0, 1, 2, 3}) {
            pools.free(0, segment, index);
        }
    }
    ASSERT_EQ(list_head(&user.pools.pools), &user.chunks[0]->pool.list_entry);
    ASSERT_FALSE(user.chunks[0]->view().full());
    ASSERT_FALSE(user.chunks[3]->view().full());
    pools.free(1, 1);
    pools.free(3, 1);
    pools.free(0, 3);
    pools.free(2, 1);
    pools.expect_order({pools.chunk(2, 1), pools.chunk(0, 3), pools.chunk(1, 1), pools.chunk(3, 1)});
}

// The segment goes neither out of the list and back nor to its pool and back on the edges.
TEST(PoolAllocator, CacheOfChunks) {
    PoolUser user{{.chunk_size_log2 = 14, .segment_size_log2 = 12, .reserved_size = ranges_size}}; // the first 1 KiB is taken
    std::vector<void*> allocated;
    for (uint i = 0; i < 4; i++) {
        allocated.push_back(user.allocate(1024)); // 3 chunks in the first segment, one in the second
    }
    SegmentChunkPoolView first{user.segment(allocated[0])};
    SegmentChunkPoolView second{user.segment(allocated[3])};
    ASSERT_TRUE(first.full());
    const CachedChunk& cached = user.pools.cached_chunks[first.size().index];

    // the first free chunk of a full segment
    user.deallocate(allocated[1], 1024);
    EXPECT_EQ(cached.chunk, allocated[1]);
    EXPECT_TRUE(first.full());
    // the place is occupied, so the last chunk of the other segment makes it empty
    user.deallocate(allocated[3], 1024);
    EXPECT_EQ(cached.chunk, allocated[1]);
    EXPECT_TRUE(second.empty());
    EXPECT_EQ(user.pools.cached_segments[first.size().index].segment, second.segment);
    // the next one goes to its segment, which is not full anymore
    user.deallocate(allocated[0], 1024);
    EXPECT_FALSE(first.full());
    check_state(user, 1);

    EXPECT_EQ(user.allocate(1024), allocated[1]);
    EXPECT_EQ(user.allocate(1024), allocated[0]);
    EXPECT_EQ(user.allocate(1024), allocated[3]);
    check_state(user, 4);
    for (void* ptr : allocated) {
        user.deallocate(ptr, 1024);
    }
    expect_everything_returned(user);
}

// What other threads have freed is not in the caches of the owner.
TEST(PoolAllocator, ReclaimedChunkIsNotCached) {
    PoolUser user{small};
    void* first = user.allocate(1000);
    void* second = user.allocate(1000);
    user.retire(first, 1000);
    EXPECT_EQ(user.reclaim(), 1024u);
    EXPECT_EQ(user.pools.cached_chunks[sizes.find(1000, 32).index].chunk, nullptr);
    check_state(user, 1);
    EXPECT_EQ(user.allocate(1000), first);
    user.deallocate(first, 1000);
    user.deallocate(second, 1000);
    expect_everything_returned(user);
}

TEST_P(PoolAllocatorTest, FullSegmentComesBack) {
    PoolUser user{small};
    std::vector<void*> allocated;
    // the first pool: 20 + 7 * 32 chunks
    for (uint i = 0; i < 20 + 7 * 32; i++) {
        allocated.push_back(user.allocate(128));
    }
    ASSERT_EQ(user.num_pools(), 1u);
    check_state(user, allocated.size());
    EXPECT_TRUE(user.chunks[0]->view().full());
    std::minstd_rand random{42};
    for (uint i = 0; i < 1000; i++) {
        // the second one takes the place that the first one leaves in the cache
        void* ptrs[2];
        for (void*& ptr : ptrs) {
            const uint64 index = random() % allocated.size();
            ptr = allocated[index];
            allocated.erase(allocated.begin() + index);
            free(user, ptr, 128);
            check_state(user, allocated.size());
        }
        for (uint j = 0; j < 2; j++) {
            void* ptr = user.allocate(128);
            ASSERT_TRUE(ptr == ptrs[0] || ptr == ptrs[1]);
            allocated.push_back(ptr);
        }
        check_state(user, allocated.size());
    }
    EXPECT_EQ(user.num_created, 1u);
    for (void* ptr : allocated) {
        free(user, ptr, 128);
    }
    expect_everything_returned(user);
}

// One empty segment of every size is kept, others go back to their pools.
TEST_P(PoolAllocatorTest, EmptySegmentIsKept) {
    PoolUser user{small};
    const uint32 index = sizes.find(4096, 32).index;
    std::vector<void*> allocated;
    for (uint i = 0; i < 7; i++) {
        allocated.push_back(user.allocate(4096));
    }
    // the first segment has no place for this size
    SegmentPoolView pool = user.chunks[0]->view();
    EXPECT_EQ(pool.num_used(), 7u);
    for (uint i = 0; i < 7; i++) {
        free(user, allocated[i], 4096);
        check_state(user, 6 - i);
    }
    // the cached chunk is there only if the owner frees
    EXPECT_EQ(pool.num_used(), GetParam() ? 1u : 2u);
    EXPECT_NE(user.pools.cached_segments[index].segment, nullptr);
    // the empty segment is used again without the pool
    EXPECT_NE(user.allocate(4096), nullptr);
    EXPECT_NE(user.allocate(4096), nullptr);
    EXPECT_EQ(pool.num_used(), 2u);
    EXPECT_EQ(user.pools.cached_segments[index].segment, nullptr);
}

// A segment of another size is taken before a new segment pool is needed.
TEST_P(PoolAllocatorTest, KeptSegmentGetsAnotherSize) {
    PoolUser user{small, 1};
    std::vector<void*> allocated;
    for (uint i = 0; i < 7; i++) {
        allocated.push_back(user.allocate(4096));
    }
    void* first = user.allocate(2048);
    ASSERT_NE(first, nullptr);
    ASSERT_TRUE(user.chunks[0]->view().full());
    free(user, allocated[0], 4096);
    free(user, allocated[1], 4096);
    check_state(user, 6);

    // One of them is empty and kept. The other one is there as well, or its chunk is in the cache of the owner.
    ASSERT_NE(user.allocate(3000), nullptr);
    check_state(user, 7);
    if (GetParam()) {
        ASSERT_NE(user.allocate(3000), nullptr);
        check_state(user, 8);
    }
    EXPECT_EQ(user.allocate(3000), nullptr);
    EXPECT_EQ(user.num_created, 1u);
}

// The first segment is empty, but it has no place for the greatest size.
TEST_P(PoolAllocatorTest, KeptSegmentWithoutPlace) {
    PoolUser user{small, 2};
    void* first = user.allocate(2048);
    ASSERT_EQ(user.segment(first), (SegmentChunkPool*)user.chunks[0]->memory);
    void* neighbour = user.allocate(3072);
    for (uint i = 0; i < 6; i++) {
        ASSERT_NE(user.allocate(4096), nullptr);
    }
    ASSERT_EQ(user.num_pools(), 1u);
    user.retire(first, 2048);
    user.reclaim();
    check_state(user, 7);
    // so a new segment pool is needed, and the first one is still there for others
    EXPECT_TRUE(user.chunks[0]->contains(neighbour));
    EXPECT_NE(user.allocate(4096), nullptr);
    EXPECT_EQ(user.num_pools(), 2u);
    check_state(user, 8);
    EXPECT_EQ(user.allocate(2048), first);
    check_state(user, 9);
}

// A segment pool whose only free segment does not fit stays in the list and does not hide the next ones.
TEST(PoolAllocator, UnfitPoolDoesNotHideOthers) {
    PoolUser user{small, 2};
    std::vector<void*> allocated;
    for (uint i = 0; i < 14; i++) {
        allocated.push_back(user.allocate(4096));
        ASSERT_NE(allocated.back(), nullptr);
    }
    ASSERT_EQ(user.allocate(4096), nullptr);
    check_state(user, 14);
    EXPECT_FALSE(user.chunks[0]->view().full());
    EXPECT_FALSE(user.chunks[1]->view().full());
    // Two free segments in every pool, whichever is the first in the list. One segment of each pool is what the caches hold.
    for (uint i : {0, 7, 1, 8}) {
        user.deallocate(allocated[i], 4096);
    }
    for (uint i = 0; i < 4; i++) {
        ASSERT_NE(user.allocate(4096), nullptr) << i;
    }
    check_state(user, 14);
    // both first segments are used by smaller sizes
    EXPECT_NE(user.allocate(2048), nullptr);
    EXPECT_NE(user.allocate(1024), nullptr);
    EXPECT_TRUE(user.chunks[0]->view().full());
    EXPECT_TRUE(user.chunks[1]->view().full());
    EXPECT_EQ(user.allocate(512), nullptr);
    check_state(user, 16);
}

TEST_P(PoolAllocatorTest, EmptyPoolIsReleased) {
    PoolUser user{small};
    std::vector<void*> allocated;
    for (uint i = 0; i < 70; i++) {
        allocated.push_back(user.allocate(4096));
    }
    EXPECT_EQ(user.num_pools(), 10u);
    for (uint i = 0; i < 70; i++) {
        free(user, allocated[i], 4096);
        check_state(user, 69 - i);
    }
    // what is cached belongs to at most two pools
    EXPECT_LE(user.num_pools(), 2u);
    EXPECT_GE(user.num_pools(), 1u);
    expect_everything_returned(user);
}

// All segments of one pool are reclaimed at once, the pool is released after the last of them.
TEST(PoolAllocator, ReclaimOfManySegments) {
    for (bool keep_one : {false, true}) {
        PoolUser user{small};
        // empty segments of these sizes are kept already, so they do not hold the pool
        std::vector<std::pair<void*, uint64>> others;
        for (uint64 size : {128, 1024, 4096}) {
            others.push_back({user.allocate(size), size});
        }
        std::vector<std::pair<void*, uint64>> allocated;
        uint64 bytes = 0;
        for (uint i = 0; i < 40; i++) {
            for (uint64 size : {128, 1024, 4096}) {
                allocated.push_back({user.allocate(size), size});
                bytes += size;
            }
        }
        for (auto [ptr, size] : others) {
            user.deallocate(ptr, size);
        }
        check_state(user, allocated.size());
        const uint64 num_pools = user.num_pools();
        ASSERT_GT(num_pools, 5u);
        if (keep_one) {
            bytes -= allocated.back().second;
            allocated.pop_back();
        }
        for (auto [ptr, size] : allocated) {
            user.retire(ptr, size);
        }
        EXPECT_EQ(user.num_pools(), num_pools);
        EXPECT_EQ(user.reclaim(), bytes);
        EXPECT_EQ(user.reclaim(), 0u);
        check_state(user, keep_one);
        EXPECT_LE(user.num_pools(), 7u);
        EXPECT_LT(user.num_pools(), num_pools);
        if (!keep_one) {
            expect_everything_returned(user);
        }
    }
}

TEST(PoolAllocator, TakeIdle) {
    PoolUser user{small};
    std::vector<void*> allocated;
    for (uint64 size : {32, 100, 1000, 2000, 3000, 4000, 4096}) {
        for (uint i = 0; i < 100; i++) {
            allocated.push_back(user.allocate(size));
        }
        for (uint i = 0; i < 100; i++) {
            user.deallocate(allocated[i], size);
        }
        allocated.clear();
    }
    void* last = user.allocate(500);
    EXPECT_GT(user.num_pools(), 0u);
    user.release_idle();
    // the last chunk of the size is in its segment now, not in the cache
    check_state(user, 1);
    EXPECT_EQ(user.num_pools(), 1u);
    EXPECT_EQ(user.find(last)->view().num_used(), 1u);
    user.deallocate(last, 500);
    EXPECT_EQ(user.num_pools(), 1u);
    expect_everything_returned(user);
}

namespace {
    struct ModelConfig {
        const char* name;
        SegmentPoolChunkConfig chunk;
        uint32 max_chunks;
    };

    void PrintTo(const ModelConfig& config, std::ostream* out) {
        *out << config.name;
    }

    struct PoolAllocatorModel : testing::TestWithParam<ModelConfig> {};

    struct Object {
        char* ptr;
        uint64 size;
        uint64 alignment;
        char value;
    };
}

INSTANTIATE_TEST_SUITE_P(Config, PoolAllocatorModel, testing::Values(
    ModelConfig{"small", small, 40},
    ModelConfig{"small_shadow", {.chunk_size_log2 = 15, .segment_size_log2 = 12, .reserved_size = ranges_size, .with_shadow = true}, 40},
    ModelConfig{"exhausted", small, 4},
    ModelConfig{"reserved", {.chunk_size_log2 = 15, .segment_size_log2 = 12, .reserved_size = 2048, .with_shadow = true}, 8},
    ModelConfig{"one_segment", {.chunk_size_log2 = 13, .segment_size_log2 = 13, .reserved_size = ranges_size}, 60},
    ModelConfig{"big_segments", {.chunk_size_log2 = 18, .segment_size_log2 = 16, .reserved_size = ranges_size, .with_shadow = true}, 8}
), [](const auto& info) { return info.param.name; });

// Random work of the owner and of other threads, which take turns here. The load goes up and down, so that everything becomes full and empty.
TEST_P(PoolAllocatorModel, RandomOperations) {
    PoolUser user{GetParam().chunk, GetParam().max_chunks};
    std::minstd_rand random{42};
    std::vector<Object> live;
    uint64 num_retired = 0;
    uint64 num_failed = 0;
    uint64 most_pools = 0;
    for (uint i = 0; i < 40000; i++) {
        const bool grow = i / 4000 % 2 == 0;
        const uint64 op = random() % 100;
        if (op < (grow ? 60 : 35)) {
            const uint64 size = 1 + random() % (intpow2(5 + random() % 8));
            const uint64 alignment = intpow2(random() % 13);
            auto* ptr = (char*)user.allocate(size, alignment);
            if (!ptr) {
                num_failed++;
                continue;
            }
            ASSERT_TRUE(is_aligned(ptr, alignment));
            Object object{ptr, size, alignment, (char)random()};
            std::memset(ptr, object.value, size);
            live.push_back(object);
        } else if (op < 97) {
            if (live.empty()) {
                continue;
            }
            std::swap(live[random() % live.size()], live.back());
            Object object = live.back();
            live.pop_back();
            ASSERT_TRUE(std::all_of(object.ptr, object.ptr + object.size, [&](char byte) { return byte == object.value; }));
            if (random() % 2) {
                user.deallocate(object.ptr, object.size, object.alignment);
            } else {
                user.retire(object.ptr, object.size, object.alignment);
                num_retired++;
            }
        } else if (op < 99) {
            user.reclaim();
            num_retired = 0;
        } else {
            user.release_idle();
        }
        most_pools = std::max(most_pools, user.num_pools());
        if (i % 16 == 0) {
            ASSERT_NO_FATAL_FAILURE(check_state(user, live.size() + num_retired));
        }
    }
    EXPECT_GT(most_pools, 3u);
    if (GetParam().max_chunks == 4) {
        EXPECT_GT(num_failed, 100u);
    }
    for (Object object : live) {
        user.deallocate(object.ptr, object.size, object.alignment);
    }
    expect_everything_returned(user);

    // all of the memory can be used again
    uint64 num_chunks = 0;
    while (user.allocate(1024)) {
        num_chunks++;
    }
    const SegmentLayout layout = user.chunks[0]->view().layout();
    uint64 expected = 0;
    for (uint32 i = 0; i < layout.num_segments(); i++) {
        const PoolSize size = sizes.find(1024, 32);
        expected += layout.fits(i, size) ? layout.end_chunk(size) - layout.first_chunk(i, size) : 0;
    }
    EXPECT_EQ(num_chunks, expected * GetParam().max_chunks);
}

namespace {
    // Objects of the owner are freed by two other threads and by itself.
    void test_concurrent_retire(bool shadow) {
        constexpr uint num_slots = 64;
        const uint64 num_allocations = 200000;
        SegmentPoolChunkConfig config = small;
        config.with_shadow = shadow;
        PoolUser user{config, 8};
        // all chunks exist before other threads start
        std::vector<void*> all;
        while (void* ptr = user.allocate(4096)) {
            all.push_back(ptr);
        }
        for (void* ptr : all) {
            user.deallocate(ptr, 4096);
        }
        ASSERT_EQ(user.chunks.size(), 8u);

        struct Content {
            uint64 size;
            uint64 value;
        };
        std::vector<std::atomic<Content*>> slots(num_slots);
        std::atomic<bool> done{false};
        std::atomic<uint64> num_retired{0};
        run_threads(3, [&](uint thread) {
            std::minstd_rand random{thread + 1};
            if (thread) {
                for (bool stop = false; !stop;) {
                    stop = done.load(std::memory_order_acquire);
                    for (auto& slot : slots) {
                        if (Content* content = slot.exchange(nullptr, std::memory_order_acquire)) {
                            const uint64 size = content->size;
                            ASSERT_EQ(content->value, (uint64)content ^ size);
                            user.retire(content, size);
                            num_retired.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
                return;
            }
            for (uint64 i = 0; i < num_allocations; i++) {
                const uint64 size = 16 + random() % (intpow2(5 + random() % 7));
                auto* content = (Content*)user.allocate(size);
                if (!content) {
                    user.reclaim();
                    continue;
                }
                *content = {size, (uint64)content ^ size};
                Content* old = slots[random() % num_slots].exchange(content, std::memory_order_acq_rel);
                if (old) {
                    user.deallocate(old, old->size);
                }
                if (random() % 64 == 0) {
                    user.reclaim();
                }
            }
            done.store(true, std::memory_order_release);
        });
        for (auto& slot : slots) {
            ASSERT_EQ(slot.load(), nullptr);
        }
        EXPECT_GT(num_retired.load(), 100u);
        expect_everything_returned(user);
    }
}

TEST(PoolAllocator, ConcurrentRetire) {
    test_concurrent_retire(false);
}

TEST(PoolAllocator, ConcurrentRetireWithShadow) {
    test_concurrent_retire(true);
}

// asan keeps its state per process. If the allocator passes to a process where the memory was a part of an arena before, everything in it may
// be poisoned there.
TEST(PoolAllocator, MemoryPoisonedInAnotherProcess) {
    constexpr uint64 sizes_of_requests[] = {50, 200, 1000, 3000, 4000};
    PoolUser user{small};
    std::vector<std::pair<void*, uint64>> allocated;
    for (uint i = 0; i < 300; i++) {
        const uint64 size = sizes_of_requests[i % 5];
        allocated.push_back({user.allocate(size), size});
    }
    // all lists and both caches have something
    auto free_some = [&](uint first, bool retire) {
        for (uint64 i = first; i < allocated.size(); i += 7) {
            auto& [ptr, size] = allocated[i];
            if (ptr && retire) {
                user.retire(ptr, size);
            } else if (ptr) {
                user.deallocate(ptr, size);
            }
            ptr = nullptr;
        }
    };
    free_some(0, false);
    free_some(1, true);
    user.reclaim();
    free_some(2, true);

    for (SegmentPoolChunk* chunk : user.chunks) {
        poison_memory(chunk->memory, chunk->size());
    }
    user.view.unpoison_handles();
    free_some(3, true);
    user.reclaim();
    free_some(4, false);
    for (uint i = 0; i < 300; i++) {
        const uint64 size = sizes_of_requests[4 - i % 5];
        void* ptr = user.allocate(size);
        std::memset(ptr, 1, size);
        allocated.push_back({ptr, size});
    }
    for (uint i = 0; i < 7; i++) {
        free_some(i, i % 2);
        user.reclaim();
    }
    expect_everything_returned(user);
}

TEST(PoolAllocatorDeathTest, InvalidFree) {
    PoolUser user{{.chunk_size_log2 = 15, .segment_size_log2 = 12, .reserved_size = ranges_size, .with_shadow = true}};
    char* ptr = (char*)user.allocate(100);
    void* freed = user.allocate(100);
    void* cached = user.allocate(100);
    user.deallocate(freed, 100);
    EXPECT_DEATH(user.deallocate(ptr + 32, 100), "there is no allocation of a pool at this address");
    EXPECT_DEATH(user.deallocate(ptr, 200), "another size or alignment");
    EXPECT_DEATH(user.deallocate(freed, 100), "double free");
    EXPECT_DEATH(user.retire(freed, 100), "double free");
    // the last chunk of the segment stays in the cache, this is a free as well
    user.deallocate(cached, 100);
    user.deallocate(ptr, 100);
    ASSERT_EQ(user.pools.cached_chunks[sizes.find(100, 32).index].chunk, ptr);
    EXPECT_DEATH(user.deallocate(ptr, 100), "double free");
    EXPECT_DEATH(user.retire(ptr, 100), "double free");
}

TEST(PoolAllocatorDeathTest, UnsuitablePool) {
    PoolUser user{small};
    SegmentPoolChunk chunk{&user.root, {.chunk_size_log2 = 12, .segment_size_log2 = 12, .reserved_size = ranges_size}};
    EXPECT_DEATH((void)user.view.allocate_from(&chunk.pool, 4096, sizes.find(4096, 32)), "segment pool cannot serve the request");
    SegmentPoolChunk without_place{&user.root, {.chunk_size_log2 = 12, .segment_size_log2 = 12, .reserved_size = ranges_size - 1}};
    EXPECT_DEATH((void)user.view.allocate_from(&without_place.pool, 32, sizes.find(32, 32)), "segment pool has no place for ranges");
}
