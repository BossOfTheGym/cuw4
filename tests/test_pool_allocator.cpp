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

    // 8 segments of 4 KiB, handles take 1 KiB of the first one
    constexpr SegmentPoolChunkConfig small{.chunk_size_log2 = 15, .segment_size_log2 = 12};

    // Does what the tla does: gives segment pools to the allocator and takes them back. Memory of a pool that was released is used for
    // the next one. When there is no memory for a new one the allocator gives up what it keeps.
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
            while (SegmentPool* pool = view.take_idle()) {
                release(pool);
            }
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

    // Every segment and every segment pool is exactly where its state tells, everything is counted.
    void check_state(PoolUser& user, uint64 num_live) {
        PoolAllocator& pools = user.pools;
        std::set<SegmentPool*> open_pools = list_elements<SegmentPool>(&pools.pools);
        std::set<SegmentChunkPool*> listed[PoolSize::num_sizes];
        uint64 num_listed = 0;
        for (uint32 i = 0; i < PoolSize::num_sizes; i++) {
            listed[i] = list_elements<SegmentChunkPool>(&pools.segments[i]);
            num_listed += listed[i].size();
            if (const IdleSegment& idle = pools.idle_segments[i]) {
                ASSERT_TRUE(SegmentChunkPoolView{idle.segment}.empty());
                ASSERT_EQ(SegmentChunkPoolView{idle.segment}.size().index, i);
                ASSERT_EQ(&user.find(SegmentChunkPoolView{idle.segment}.memory())->pool, idle.pool);
            }
        }

        uint64 num_chunks = 0;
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
                num_chunks += segment.num_used();
                const uint32 index = segment.size().index;
                const bool in_list = listed[index].count(segment.segment);
                num_listed -= in_list;
                ASSERT_EQ(segment.empty(), pools.idle_segments[index].segment == segment.segment) << "an empty segment is not released";
                ASSERT_EQ(in_list, !segment.empty() && !segment.full()) << "exactly the partly used segments are in the lists";
                ASSERT_EQ(in_list, segment.segment->list_entry.next != nullptr);
            }
            ASSERT_EQ(num_used, pool.num_used());
        }
        ASSERT_EQ(num_chunks, num_live);
        ASSERT_EQ(num_listed, 0u) << "a segment that is not in use or has another size is in a list";
        ASSERT_EQ(num_open_pools, open_pools.size());
    }

    void expect_everything_returned(PoolUser& user) {
        user.reclaim();
        user.release_idle();
        check_state(user, 0);
        EXPECT_EQ(user.num_pools(), 0u);
        for (const IdleSegment& idle : user.pools.idle_segments) {
            EXPECT_FALSE(idle);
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
    // the empty segments of all four sizes are kept, so nothing was released in between
    EXPECT_EQ(user.num_created, 1u);
    expect_everything_returned(user);
}

// A segment is in the list of its size only while it is partly used.
TEST_P(PoolAllocatorTest, SegmentMovesOnTheEdges) {
    PoolUser user{small};
    void* other = user.allocate(32); // takes the first segment, a part of it belongs to handles
    ListEntry* list = &user.pools.segments[sizes.find(1024, 32).index];
    std::vector<void*> allocated;
    for (uint i = 0; i < 4; i++) {
        ASSERT_EQ(list_empty(list), i == 0);
        allocated.push_back(user.allocate(1024)); // all chunks of a segment
    }
    SegmentChunkPoolView first{user.segment(allocated[0])};
    ASSERT_TRUE(first.full());
    // the allocation of the last chunk removes it, every free brings it back
    for (uint i = 0; i < 3; i++) {
        ASSERT_TRUE(list_empty(list));
        free(user, allocated[1], 1024);
        ASSERT_EQ(list_head(list), &first.segment->list_entry);
        check_state(user, 4);
        ASSERT_EQ(user.allocate(1024), allocated[1]);
        check_state(user, 5);
    }

    // it comes back to the head
    allocated.push_back(user.allocate(1024));
    SegmentChunkPoolView second{user.segment(allocated[4])};
    ASSERT_NE(second.segment, first.segment);
    EXPECT_EQ(list_elements<SegmentChunkPool>(list).size(), 1u);
    free(user, allocated[0], 1024);
    EXPECT_EQ(list_head(list), &first.segment->list_entry);
    EXPECT_EQ(list_elements<SegmentChunkPool>(list).size(), 2u);
    ASSERT_EQ(user.allocate(1024), allocated[0]);
    check_state(user, 6);

    // an empty one leaves the list and is kept
    const IdleSegment& idle = user.pools.idle_segments[first.size().index];
    EXPECT_FALSE(idle);
    free(user, allocated[4], 1024);
    EXPECT_TRUE(list_empty(list));
    EXPECT_EQ(idle.segment, second.segment);
    check_state(user, 5);
    for (uint i = 0; i < 4; i++) {
        free(user, allocated[i], 1024);
        check_state(user, 4 - i);
    }
    // only one is kept
    EXPECT_TRUE(list_empty(list));
    EXPECT_EQ(idle.segment, second.segment);
    EXPECT_EQ(user.chunks[0]->view().num_used(), 2u);
    // it is taken when the list is empty
    ASSERT_EQ(user.segment(user.allocate(1024)), second.segment);
    EXPECT_FALSE(idle);
    EXPECT_EQ(list_head(list), &second.segment->list_entry);
    free(user, allocated[4], 1024);
    free(user, other, 32);
    expect_everything_returned(user);
}

// A segment of one chunk is full or empty, so it is never in a list.
TEST_P(PoolAllocatorTest, SegmentOfOneChunk) {
    PoolUser user{small};
    ListEntry* list = &user.pools.segments[sizes.find(4096, 32).index];
    std::vector<void*> allocated;
    for (uint i = 0; i < 10; i++) {
        allocated.push_back(user.allocate(4096));
        ASSERT_TRUE(list_empty(list));
        check_state(user, i + 1);
    }
    for (uint i = 0; i < 10; i++) {
        free(user, allocated[i], 4096);
        ASSERT_TRUE(list_empty(list));
        check_state(user, 9 - i);
    }
    expect_everything_returned(user);
}

// The segment that was kept is in use again, so another one may take its place.
TEST(PoolAllocator, IdleSegmentIsReplaced) {
    PoolUser user{small};
    const uint32 index = sizes.find(4096, 32).index;
    void* a = user.allocate(4096);
    void* b = user.allocate(4096);
    void* c = user.allocate(4096);
    user.deallocate(a, 4096);
    EXPECT_EQ(user.pools.idle_segments[index].segment, user.segment(a));
    EXPECT_EQ(user.allocate(4096), a);
    EXPECT_FALSE(user.pools.idle_segments[index]);
    user.deallocate(b, 4096);
    EXPECT_EQ(user.pools.idle_segments[index].segment, user.segment(b));
    check_state(user, 2);
    // there is an empty one already
    user.deallocate(a, 4096);
    EXPECT_EQ(user.pools.idle_segments[index].segment, user.segment(b));
    EXPECT_EQ(user.chunks[0]->view().num_used(), 2u);
    check_state(user, 1);
    user.deallocate(c, 4096);
    check_state(user, 0);
    expect_everything_returned(user);
}

// What other threads have freed goes to its segment.
TEST(PoolAllocator, ReclaimedChunkIsNotCached) {
    PoolUser user{small};
    void* first = user.allocate(1000);
    void* second = user.allocate(1000);
    user.retire(first, 1000);
    EXPECT_EQ(SegmentChunkPoolView{user.segment(first)}.num_used(), 2u);
    EXPECT_EQ(user.reclaim(), 1024u);
    EXPECT_EQ(SegmentChunkPoolView{user.segment(first)}.num_used(), 1u);
    check_state(user, 1);
    EXPECT_EQ(user.allocate(1000), first);
    user.deallocate(first, 1000);
    user.deallocate(second, 1000);
    expect_everything_returned(user);
}

TEST_P(PoolAllocatorTest, FullSegmentComesBack) {
    PoolUser user{small};
    std::vector<void*> allocated;
    // the first pool: 16 + 7 * 32 chunks
    for (uint i = 0; i < 16 + 7 * 32; i++) {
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
    EXPECT_EQ(pool.num_used(), 1u);
    EXPECT_TRUE(user.pools.idle_segments[index]);
    // the empty segment is used again without the pool
    EXPECT_NE(user.allocate(4096), nullptr);
    EXPECT_NE(user.allocate(4096), nullptr);
    EXPECT_EQ(pool.num_used(), 2u);
    EXPECT_FALSE(user.pools.idle_segments[index]);
}

// If there is no memory for a new segment pool, an empty segment is used for another size.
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

    // the first one of them is kept
    const IdleSegment& idle = user.pools.idle_segments[sizes.find(4096, 32).index];
    ASSERT_EQ(idle.segment, user.segment(allocated[0]));
    ASSERT_EQ(user.allocate(3000), allocated[1]);
    check_state(user, 7);
    ASSERT_TRUE(idle);
    ASSERT_EQ(user.allocate(3000), allocated[0]);
    check_state(user, 8);
    ASSERT_FALSE(idle);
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
    // Two free segments in every pool, whichever is the first in the list. One of the four is kept empty.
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
    // the one with the empty segment that is kept
    EXPECT_EQ(user.num_pools(), 1u);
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
    // all lists have something, empty segments are kept too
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
    char* ptr = (char*)user.allocate(100);
    void* freed = user.allocate(100);
    void* last = user.allocate(100);
    user.deallocate(freed, 100);
    EXPECT_DEATH(user.deallocate(ptr + 32, 100), "there is no allocation of a pool at this address");
    EXPECT_DEATH(user.deallocate(ptr, 200), "another size or alignment");
    EXPECT_DEATH(user.deallocate(freed, 100), "double free");
    EXPECT_DEATH(user.retire(freed, 100), "double free");
    // the segment is empty and kept
    user.deallocate(last, 100);
    user.deallocate(ptr, 100);
    ASSERT_TRUE(user.pools.idle_segments[sizes.find(100, 32).index]);
    EXPECT_DEATH(user.deallocate(ptr, 100), "double free");
    EXPECT_DEATH(user.retire(ptr, 100), "double free");
}

TEST(PoolAllocatorDeathTest, UnsuitablePool) {
    PoolUser user{small};
    SegmentPoolChunk chunk{&user.root, {.chunk_size_log2 = 12, .segment_size_log2 = 12}};
    EXPECT_DEATH((void)user.view.allocate_from(&chunk.pool, 4096, sizes.find(4096, 32)), "segment pool cannot serve the request");
}
