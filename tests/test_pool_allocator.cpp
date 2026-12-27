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
    constexpr PoolConfig sizes{.max_size_log2 = 12, .segment_size_log2 = 12};

    // 8 segments of 4 KiB, handles and lists leave 128 bytes of the first one
    constexpr SegmentPoolChunkConfig small{.chunk_size_log2 = 15, .segment_size_log2 = 12};

    // Does what the tla does: gives segment pools to the allocator and takes them back. Memory of a pool that was released is used for
    // the next one. When there is no memory for a new one the allocator gives up what it keeps.
    struct PoolUser {
        explicit PoolUser(const SegmentPoolChunkConfig& config, uint32 max_chunks = 64) : config{config}, max_chunks{max_chunks} {
            this->config.reserved_size = std::max(config.reserved_size, PoolAllocator::reserved_size);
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
            if (unused.empty() && chunks.size() == max_chunks) {
                release_idle();
                if (void* ptr = view.allocate(size, pool_size)) {
                    return ptr;
                }
                if (unused.empty()) {
                    return nullptr;
                }
            }
            if (unused.empty()) {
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
            view.release_idle([this](SegmentPool* pool) { release(pool); });
        }

        void release(SegmentPool* pool) {
            if (!pool) {
                return;
            }
            CUW4_CHECK(SegmentPoolView{pool}.empty(), "segment pool that is in use is released");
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

        // of the segment pool the pointer belongs to
        DeferredList* list(const void* ptr, uint64 size) const {
            return PoolAllocatorView::list_(&find(ptr)->pool, sizes.find(size, 32));
        }

        DeferredList* current(uint64 size) const {
            return pools.current[sizes.find(size, 32).index];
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

    // Walks through the list. Its chunks are in use for their segments, there are no equal ones.
    void check_chunks(const DeferredList* list) {
        SegmentPoolView pool{list->pool};
        std::set<void*> chunks;
        for (void* head : {list->head, list->old}) {
            for (void* chunk = head; chunk; chunk = load_chunk_link(chunk)) {
                ASSERT_TRUE(chunks.insert(chunk).second) << "a chunk is deferred twice";
                SegmentChunkPoolView segment{pool.segment(chunk)};
                ASSERT_TRUE(segment.in_use());
                ASSERT_EQ(segment.size(), PoolAllocatorView::size_(list));
                ASSERT_LT(segment.segment->range.number(chunk) - segment.segment->range.first, segment.capacity());
            }
        }
        ASSERT_EQ(chunks.size(), list->count);
    }

    // Every segment, every list and every segment pool is exactly where its state tells, everything is counted.
    void check_state(PoolUser& user, uint64 num_live) {
        PoolAllocator& pools = user.pools;
        ASSERT_EQ(pools.none.head, nullptr);
        std::set<SegmentPool*> open_pools = list_elements<SegmentPool>(&pools.pools);
        std::set<DeferredList*> listed[PoolSize::num_sizes];
        uint64 num_listed = 0;
        for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
            listed[i] = list_elements<DeferredList>(&pools.listed[i]);
            num_listed += listed[i].size();
        }

        uint64 num_in_use = 0;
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

            uint32 num_segments = 0;
            for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
                const PoolSize size{(uint8)i};
                const DeferredList* list = PoolAllocatorView::list_(&chunk->pool, size);
                ASSERT_NO_FATAL_FAILURE(check_chunks(list));

                DeferredList expected;
                uint32 first = 0;
                uint32 num_empty = 0;
                for (uint32 j = pool.layout().num_segments(); j-- > 0;) {
                    SegmentChunkPoolView segment{pool.segment_at(j)};
                    if (segment.in_use() && segment.size() == size) {
                        expected.num_segments++;
                        expected.taken += segment.num_used();
                        expected.available += segment.capacity() - segment.num_used();
                        first = segment.full() ? first : j;
                        num_empty += segment.empty();
                    }
                }
                num_segments += list->num_segments;
                num_in_use += list->taken - list->count;
                ASSERT_EQ(list->num_segments, expected.num_segments);
                ASSERT_EQ(list->taken, expected.taken);
                ASSERT_EQ(list->available, expected.available);
                if (list->available) {
                    ASSERT_LE(list->first, first) << "a segment that is not full is never found";
                }

                const bool current = pools.current[i] == list;
                const bool in_list = listed[i].count((DeferredList*)list);
                num_listed -= in_list;
                ASSERT_EQ(in_list, !current && (list->count || list->available));
                ASSERT_LT(list->count, deferred_limit(size, pool.layout().segment_size()));
                if (list->num_segments) {
                    ASSERT_LT(list->count, list->threshold) << "the next free is not noticed";
                }
                if (!current || list->num_segments > 1) {
                    ASSERT_TRUE(!list->num_segments || list->count < list->taken) << "segments that nobody uses are not released";
                    ASSERT_EQ(num_empty, 0u);
                }
            }
            ASSERT_EQ(num_segments, pool.num_used());
        }
        ASSERT_EQ(num_in_use, num_live);
        ASSERT_EQ(num_listed, 0u) << "a list of a released pool is linked";
        ASSERT_EQ(num_open_pools, open_pools.size());
    }

    void expect_everything_returned(PoolUser& user) {
        user.reclaim();
        user.release_idle();
        check_state(user, 0);
        EXPECT_EQ(user.num_pools(), 0u);
        for (const DeferredList* list : user.pools.current) {
            EXPECT_EQ(list, &user.pools.none);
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
    user.view.release_idle([](SegmentPool*) { ADD_FAILURE() << "there is nothing to release"; });
}

TEST(PoolAllocator, Limits) {
    constexpr uint64 segment = 1 << 18;
    for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
        const PoolSize size{(uint8)i};
        const uint32 limit = deferred_limit(size, segment);
        const uint32 portion = deferred_portion(limit);
        EXPECT_GE(limit, 2u);
        EXPECT_LE(limit, conf_max_deferred);
        EXPECT_GE(portion, 1u);
        EXPECT_LE(portion, conf_max_deferred_portion);
        EXPECT_LT(portion, limit);
        if (size.size() <= segment / 4) {
            EXPECT_LE(limit * size.size(), segment / 2);
        }
    }
    EXPECT_EQ(deferred_limit(PoolSize::power(5), segment), 512u);
    EXPECT_EQ(deferred_limit(PoolSize::power(10), segment), 128u);
    EXPECT_EQ(deferred_limit(PoolSize::power(15), segment), 4u);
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
        // all this time the segment knew nothing
        EXPECT_EQ(SegmentChunkPoolView{user.segment(ptr)}.num_used(), 1u);
        user.deallocate(ptr, size);
    }
    // the segments of all four sizes are kept, so nothing was released in between
    EXPECT_EQ(user.num_created, 1u);
    expect_everything_returned(user);
}

// A list gets longer only until the limit, then a portion goes back to the segments. One operation never does more.
TEST(PoolAllocator, WorkIsBounded) {
    PoolUser user{{.chunk_size_log2 = 18, .segment_size_log2 = 15}};
    for (uint64 size : {32, 100, 500, 1000, 4000}) {
        const uint32 limit = deferred_limit(sizes.find(size, 32), 1 << 15);
        const uint32 portion = deferred_portion(limit);
        std::vector<void*> allocated;
        for (uint i = 0; i < 6 * limit + 100; i++) {
            const DeferredList* before = user.current(size);
            const uint32 taken = before->taken;
            allocated.push_back(user.allocate(size));
            const DeferredList* list = user.current(size);
            if (list == before) {
                ASSERT_LE(list->taken, taken + portion);
            }
            ASSERT_LT(list->count, portion);
        }
        // the first one stays, so nothing can be released as a whole in its segment pool
        uint32 longest = 0;
        uint64 num_drops = 0;
        for (uint i = 1; i < allocated.size(); i++) {
            DeferredList* list = user.list(allocated[i], size);
            if (list != user.list(allocated[0], size)) {
                user.deallocate(allocated[i], size);
                continue;
            }
            const uint32 taken = list->taken;
            user.deallocate(allocated[i], size);
            ASSERT_LT(list->count, limit);
            ASSERT_LE(taken, list->taken + portion);
            longest = std::max(longest, list->count);
            num_drops += taken != list->taken;
        }
        EXPECT_EQ(longest, limit - 1);
        EXPECT_GT(num_drops, 1u);
        check_state(user, 1);
        user.deallocate(allocated[0], size);
        check_state(user, 0);
    }
    expect_everything_returned(user);
}

// Allocations take what was freed into the current segment pool, a free goes to the segment pool of its chunk.
TEST(PoolAllocator, NextPoolBecomesCurrent) {
    PoolUser user{small};
    std::vector<void*> allocated;
    for (uint i = 0; i < 3 * 7 * 4; i++) {
        allocated.push_back(user.allocate(1024));
    }
    ASSERT_EQ(user.num_pools(), 3u);
    void* first = allocated[0];
    void* second = allocated[7 * 4];
    void* third = allocated[2 * 7 * 4];
    ASSERT_EQ(user.current(1024), user.list(third, 1024));
    // the first two have nothing, so they are in no list
    EXPECT_TRUE(list_empty(&user.pools.listed[sizes.find(1024, 32).index]));
    user.deallocate(first, 1024);
    user.deallocate(second, 1024);
    user.deallocate(third, 1024);
    check_state(user, 3 * 7 * 4 - 3);
    EXPECT_EQ(user.list(first, 1024)->count, 1u);
    EXPECT_EQ(user.list(second, 1024)->count, 1u);
    EXPECT_EQ(user.list(third, 1024)->count, 1u);
    // the current one first, then the one that waits for the shortest time
    for (void* expected : {third, second, first}) {
        ASSERT_EQ(user.allocate(1024), expected);
        ASSERT_EQ(user.current(1024), user.list(expected, 1024));
    }
    check_state(user, 3 * 7 * 4);
    EXPECT_EQ(user.num_created, 3u);
    for (void* ptr : allocated) {
        user.deallocate(ptr, 1024);
    }
    expect_everything_returned(user);
}

// Segments are in no list, but none of them is lost while it is not empty.
TEST_P(PoolAllocatorTest, PartlyUsedSegmentsAreFound) {
    PoolUser user{small};
    std::vector<void*> allocated;
    for (uint i = 0; i < 1 + 7 * 32; i++) {
        allocated.push_back(user.allocate(128));
    }
    ASSERT_EQ(user.num_pools(), 1u);
    EXPECT_TRUE(user.chunks[0]->view().full());
    for (uint step : {2, 3, 7, 31, 40}) {
        uint64 num_freed = 0;
        for (uint i = 0; i < allocated.size(); i += step) {
            free(user, allocated[i], 128);
            num_freed++;
        }
        check_state(user, allocated.size() - num_freed);
        std::set<void*> live;
        for (uint i = 0; i < allocated.size(); i++) {
            allocated[i] = i % step ? allocated[i] : user.allocate(128);
            ASSERT_TRUE(live.insert(allocated[i]).second);
        }
        check_state(user, allocated.size());
    }
    EXPECT_EQ(user.num_created, 1u);
    for (void* ptr : allocated) {
        free(user, ptr, 128);
    }
    expect_everything_returned(user);
}

// What other threads have freed goes to its segment.
TEST(PoolAllocator, ReclaimedChunkIsNotDeferred) {
    PoolUser user{small};
    void* first = user.allocate(1000);
    void* second = user.allocate(1000);
    user.retire(first, 1000);
    EXPECT_EQ(SegmentChunkPoolView{user.segment(first)}.num_used(), 2u);
    EXPECT_EQ(user.reclaim(), 1024u);
    EXPECT_EQ(SegmentChunkPoolView{user.segment(first)}.num_used(), 1u);
    EXPECT_EQ(user.current(1000)->count, 0u);
    check_state(user, 1);
    EXPECT_EQ(user.allocate(1000), first);
    user.deallocate(first, 1000);
    user.deallocate(second, 1000);
    expect_everything_returned(user);
}

TEST_P(PoolAllocatorTest, FullSegmentComesBack) {
    PoolUser user{small};
    std::vector<void*> allocated;
    // the first pool
    for (uint i = 0; i < 1 + 7 * 32; i++) {
        allocated.push_back(user.allocate(128));
    }
    ASSERT_EQ(user.num_pools(), 1u);
    check_state(user, allocated.size());
    EXPECT_TRUE(user.chunks[0]->view().full());
    std::minstd_rand random{42};
    for (uint i = 0; i < 1000; i++) {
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

// The current list keeps one segment, others go back to their pools although chunks of them are deferred.
TEST_P(PoolAllocatorTest, OneSegmentIsKept) {
    PoolUser user{small};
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
    EXPECT_EQ(pool.num_used(), 1u);
    EXPECT_EQ(user.current(4096)->num_segments, 1u);
    // it is used again without the pool
    EXPECT_NE(user.allocate(4096), nullptr);
    EXPECT_EQ(pool.num_used(), 1u);
    EXPECT_NE(user.allocate(4096), nullptr);
    EXPECT_EQ(pool.num_used(), 2u);
}

// If there is no memory for a new segment pool, an empty segment is used for another size.
TEST_P(PoolAllocatorTest, KeptSegmentGetsAnotherSize) {
    PoolUser user{small, 1};
    std::vector<void*> allocated;
    for (uint i = 0; i < 7; i++) {
        allocated.push_back(user.allocate(4096));
    }
    // the first segment has a place for something small only
    void* first = user.allocate(128);
    ASSERT_NE(first, nullptr);
    ASSERT_TRUE(user.chunks[0]->view().full());
    for (void* ptr : allocated) {
        free(user, ptr, 4096);
    }
    check_state(user, 1);
    std::vector<void*> others;
    while (void* ptr = user.allocate(3000)) {
        others.push_back(ptr);
        check_state(user, 1 + others.size());
    }
    // the last segment of the other size was given up too
    EXPECT_EQ(others.size(), 7u);
    EXPECT_EQ(user.current(4096), &user.pools.none);
    EXPECT_EQ(user.num_created, 1u);
}

// The first segment is empty, but it has no place for the greatest size.
TEST_P(PoolAllocatorTest, KeptSegmentWithoutPlace) {
    PoolUser user{small, 2};
    void* first = user.allocate(128);
    ASSERT_EQ(user.segment(first), (SegmentChunkPool*)user.chunks[0]->memory);
    void* neighbour = user.allocate(3072);
    for (uint i = 0; i < 6; i++) {
        ASSERT_NE(user.allocate(4096), nullptr);
    }
    ASSERT_EQ(user.num_pools(), 1u);
    free(user, first, 128);
    check_state(user, 7);
    // so a new segment pool is needed, and the first one is still there for others
    EXPECT_TRUE(user.chunks[0]->contains(neighbour));
    EXPECT_NE(user.allocate(4096), nullptr);
    EXPECT_EQ(user.num_pools(), 2u);
    check_state(user, 8);
    EXPECT_EQ(user.allocate(128), first);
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
    // two free segments in every pool, whichever is the first in the list
    for (uint i : {0, 7, 1, 8}) {
        user.deallocate(allocated[i], 4096);
    }
    for (uint i = 0; i < 4; i++) {
        ASSERT_NE(user.allocate(4096), nullptr) << i;
    }
    check_state(user, 14);
    // both first segments are used by smaller sizes
    EXPECT_NE(user.allocate(128), nullptr);
    EXPECT_NE(user.allocate(64), nullptr);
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
    // the current one
    EXPECT_EQ(user.num_pools(), 1u);
    expect_everything_returned(user);
}

// All segments of one pool are reclaimed at once, the pool is released after the last of them.
TEST(PoolAllocator, ReclaimOfManySegments) {
    for (bool keep_one : {false, true}) {
        PoolUser user{small};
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
        EXPECT_LE(user.num_pools(), 4u);
        EXPECT_LT(user.num_pools(), num_pools);
        if (!keep_one) {
            expect_everything_returned(user);
        }
    }
}

// Explicit release gives back what is deferred, wherever it is, and nothing else.
TEST(PoolAllocator, ReleaseIdle) {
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
    check_state(user, 1);
    EXPECT_EQ(user.num_pools(), 1u);
    EXPECT_EQ(user.find(last)->view().num_used(), 1u);
    // no list is current anymore, so nothing keeps the last segment
    user.deallocate(last, 500);
    EXPECT_EQ(user.num_pools(), 0u);
    expect_everything_returned(user);

    // there are deferred chunks and live ones in every segment pool
    std::vector<void*> live;
    for (uint i = 0; i < 200; i++) {
        allocated.push_back(user.allocate(500));
    }
    for (uint i = 0; i < allocated.size(); i++) {
        if (i % 10) {
            user.deallocate(allocated[i], 500);
        } else {
            live.push_back(allocated[i]);
        }
    }
    for (uint i = 0; i < 2; i++) {
        user.release_idle();
        check_state(user, live.size());
        for (void* ptr : live) {
            EXPECT_EQ(user.list(ptr, 500)->count, 0u);
        }
    }
    // the lists work as before
    for (void* ptr : live) {
        user.deallocate(ptr, 500);
    }
    check_state(user, 0);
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
    ModelConfig{"small_shadow", {.chunk_size_log2 = 15, .segment_size_log2 = 12, .with_shadow = true}, 40},
    ModelConfig{"exhausted", small, 4},
    ModelConfig{"reserved", {.chunk_size_log2 = 15, .segment_size_log2 = 12, .reserved_size = 2048, .with_shadow = true}, 8},
    ModelConfig{"one_segment", {.chunk_size_log2 = 13, .segment_size_log2 = 13}, 60},
    ModelConfig{"big_segments", {.chunk_size_log2 = 18, .segment_size_log2 = 16, .with_shadow = true}, 8}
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
    // all lists have something, empty segments included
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
    PoolUser user{{.chunk_size_log2 = 15, .segment_size_log2 = 12, .with_shadow = true}};
    char* ptr = (char*)user.allocate(200);
    void* freed = user.allocate(200);
    void* last = user.allocate(200);
    user.deallocate(freed, 200);
    EXPECT_DEATH(user.deallocate(ptr + 32, 200), "there is no allocation of a pool at this address");
    EXPECT_DEATH(user.deallocate((char*)last + 256, 200), "there is no allocation of a pool at this address");
    EXPECT_DEATH(user.deallocate(ptr, 100), "another size or alignment");
    EXPECT_DEATH(user.deallocate(freed, 200), "double free");
    EXPECT_DEATH(user.retire(freed, 200), "double free");
    // nothing is in use, but the segment is kept
    user.deallocate(last, 200);
    user.deallocate(ptr, 200);
    ASSERT_EQ(user.current(200)->num_segments, 1u);
    EXPECT_DEATH(user.deallocate(ptr, 200), "double free");
    EXPECT_DEATH(user.retire(ptr, 200), "double free");
    user.release_idle();
    EXPECT_DEATH(user.deallocate(ptr, 200), "there is no allocation of a pool at this address");
}

// Without the allocation shadow it is noticed when more is freed than was allocated.
TEST(PoolAllocatorDeathTest, DoubleFreeWithoutShadow) {
    PoolUser user{small};
    void* ptr = user.allocate(200);
    void* other = user.allocate(200);
    user.deallocate(ptr, 200);
    EXPECT_DEATH(user.deallocate(ptr, 200), "the memory was freed just now");
    user.deallocate(other, 200);
    EXPECT_DEATH(user.deallocate(ptr, 200), "more chunks are freed than allocated");
}

TEST(PoolAllocatorDeathTest, UnsuitablePool) {
    PoolUser user{small};
    SegmentPoolChunk full{&user.root, {.chunk_size_log2 = 12, .segment_size_log2 = 12, .reserved_size = PoolAllocator::reserved_size}};
    EXPECT_DEATH((void)user.view.allocate_from(&full.pool, 4096, sizes.find(4096, 32)), "segment pool cannot serve the request");
    SegmentPoolChunk chunk{&user.root, {.chunk_size_log2 = 13, .segment_size_log2 = 12}};
    EXPECT_DEATH((void)user.view.allocate_from(&chunk.pool, 32, sizes.find(32, 32)), "no place for deferred chunks");
}
