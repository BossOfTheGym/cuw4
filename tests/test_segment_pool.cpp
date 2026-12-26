#include "cuw4/core/segment_retire.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <random>
#include <utility>
#include <vector>

#include <sys/mman.h>

#include "common/checks.hpp"
#include "common/segment_pools.hpp"
#include "common/single_step.hpp"
#include "common/threads.hpp"

using namespace cuw4;

namespace {
    constexpr PoolSize size_32 = PoolSize::create(5, false);
    constexpr PoolSize size_96 = PoolSize::create(5, true);
    constexpr PoolSize size_1024 = PoolSize::create(10, false);

    // 8 segments of 4 KiB, handles take 1 KiB of the first one
    constexpr SegmentPoolChunkConfig small{.chunk_size_log2 = 15, .segment_size_log2 = 12};

    SegmentPoolChunkConfig with_shadow(SegmentPoolChunkConfig config, bool with_shadow = true) {
        config.with_shadow = with_shadow;
        return config;
    }

    struct Allocation {
        void fill() const {
            std::memset(ptr, value, size);
        }

        bool intact() const {
            return std::all_of(ptr, ptr + size, [this](char byte) { return byte == value; });
        }

        char* ptr;
        uint64 size;
        uint64 alignment;
        char value;
    };
}

TEST(SegmentPool, Create) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, small};
    SegmentPoolView view = chunk.view();
    EXPECT_EQ(view.header().owner(), &root);
    EXPECT_EQ(view.header().type(), 7u);
    EXPECT_EQ(((ChunkHandle*)&chunk.pool)->header.owner(), &root);
    EXPECT_EQ(view.memory(), chunk.memory);
    EXPECT_EQ(view.layout().num_segments(), 8u);
    EXPECT_TRUE(view.empty());
    EXPECT_FALSE(chunk.pool.chunk.retired.retired());
    EXPECT_EQ(chunk.pool.list_entry.next, nullptr);
}

TEST(SegmentPool, CreateFailure) {
    alignas(4096) static char memory[4 * 4096];
    alignas(conf_cacheline) char handle[192];
    std::vector<AllocRecord> records(sizeof(memory) / 32);
    SegmentPoolRoot root;
    const SegmentPoolConfig valid{
        .owner = &root, .type = 63, .memory = memory, .memory_size = sizeof(memory), .segment_size_log2 = 12
    };
    auto create = [&](auto&& change) {
        SegmentPoolConfig config = valid;
        change(config);
        bool created = !!SegmentPoolView::create({handle, 128}, config);
        unpoison_memory(memory, sizeof(memory));
        return created;
    };
    EXPECT_TRUE(create([](SegmentPoolConfig&) {}));
    EXPECT_FALSE(SegmentPoolView::create({}, valid));
    EXPECT_FALSE(SegmentPoolView::create({handle, 127}, valid));
    EXPECT_FALSE(SegmentPoolView::create({handle + 32, 128}, valid));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.owner = nullptr; }));
    EXPECT_FALSE(create([&](SegmentPoolConfig& config) { config.owner = (char*)&root + 32; }));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.type = 64; }));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.memory = nullptr; }));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.memory = memory + 2048; }));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.memory_size = 0; }));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.memory_size = 4096 + 2048; }));
    EXPECT_TRUE(create([](SegmentPoolConfig& config) { config.memory_size = 3 * 4096; }));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.memory_size = uint64{1} << 32; }));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.segment_size_log2 = 4; }));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.segment_size_log2 = 15; }));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.segment_size_log2 = 64; }));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.reserved_size = 4 * 4096 - 4 * 128; }));
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.reserved_size = uint64{1} << 32; }));
    EXPECT_TRUE(create([](SegmentPoolConfig& config) { config.reserved_size = 512; }));
    EXPECT_FALSE(create([&](SegmentPoolConfig& config) { config.shadow = {records.data(), sizeof(memory) / 4 - 1}; }));
    EXPECT_TRUE(create([&](SegmentPoolConfig& config) { config.shadow = {records.data(), sizeof(memory) / 4}; }));
}

TEST(SegmentPool, AcquireAndRelease) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, small};
    SegmentPoolView view = chunk.view();
    std::vector<SegmentChunkPool*> segments;
    while (SegmentChunkPool* segment = view.acquire(size_96)) {
        const uint64 index = segments.size();
        EXPECT_EQ(segment, (SegmentChunkPool*)chunk.memory + index);
        EXPECT_EQ(SegmentChunkPoolView{segment}.memory(), chunk.memory + index * 4096);
        EXPECT_EQ(segment->range.first, index ? 0u : 11u); // 1024 / 96, rounded up
        EXPECT_EQ(segment->range.end, 42u);
        EXPECT_EQ(view.segment(chunk.memory + index * 4096), segment);
        EXPECT_EQ(view.segment(chunk.memory + index * 4096 + 4095), segment);
        segments.push_back(segment);
        EXPECT_EQ(view.num_used(), segments.size());
    }
    EXPECT_EQ(segments.size(), 8u);

    // the last one that was released goes first, it can be used for another size
    view.release(segments[2]);
    view.release(segments[5]);
    EXPECT_EQ(view.acquire(size_1024), segments[5]);
    EXPECT_EQ(segments[5]->range.end, 4u);
    EXPECT_EQ(segments[5]->shared_range.end, 4u);
    EXPECT_EQ(view.acquire(size_32), segments[2]);
    EXPECT_EQ(view.acquire(size_32), nullptr);
    for (SegmentChunkPool* segment : segments) {
        EXPECT_FALSE(view.empty());
        view.release(segment);
    }
    EXPECT_TRUE(view.empty());
}

TEST(SegmentPool, Full) {
    constexpr PoolSize size_4096 = PoolSize::create(12, false);
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, small};
    SegmentPoolView view = chunk.view();
    std::vector<SegmentChunkPool*> segments;
    for (uint i = 0; i < 8; i++) {
        EXPECT_FALSE(view.full());
        segments.push_back(view.acquire(size_32));
    }
    EXPECT_TRUE(view.full());
    view.release(segments[0]);
    EXPECT_FALSE(view.full());
    // the only free segment has no place for the size, this does not make the pool full
    EXPECT_EQ(view.acquire(size_4096), nullptr);
    EXPECT_FALSE(view.full());
    EXPECT_EQ(view.acquire(size_32), segments[0]);
    EXPECT_TRUE(view.full());
}

// An empty segment that its user has kept gets another size as if it was released and acquired again.
TEST(SegmentPool, ChangeSize) {
    constexpr PoolSize size_4096 = PoolSize::create(12, false);
    for (bool shadow : {false, true}) {
        SegmentPoolRoot root;
        SegmentPoolChunk chunk{&root, with_shadow(small, shadow)};
        SegmentPoolView view = chunk.view();
        SegmentChunkPool* first = view.acquire(size_32);
        SegmentChunkPool* second = view.acquire(size_32);
        for (SegmentChunkPoolView segment : {SegmentChunkPoolView{first}, SegmentChunkPoolView{second}}) {
            std::vector<void*> allocated;
            while (void* ptr = segment.allocate(20)) {
                allocated.push_back(ptr);
            }
            for (void* ptr : allocated) {
                segment.deallocate(ptr, 20, size_32);
            }
        }

        // handles are in the first one
        EXPECT_FALSE(view.change_size(first, size_4096));
        EXPECT_EQ(SegmentChunkPoolView{first}.size(), size_32);
        EXPECT_TRUE(SegmentChunkPoolView{first}.allocate(32));
        EXPECT_TRUE(view.change_size(second, size_4096));
        EXPECT_EQ(view.num_used(), 2u);

        SegmentChunkPoolView segment{second};
        EXPECT_EQ(segment.size(), size_4096);
        EXPECT_EQ(second->shared_range.end, 1u);
        void* ptr = segment.allocate(4000);
        EXPECT_EQ(ptr, chunk.memory + 4096);
        EXPECT_TRUE(segment.full());
        segment.deallocate(ptr, 4000, size_4096);
        EXPECT_TRUE(view.change_size(second, size_1024));
        EXPECT_EQ(segment.allocate(1024), chunk.memory + 4096);
    }
}

TEST(SegmentPoolDeathTest, ChangeSizeOfUsedSegment) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, small};
    SegmentChunkPool* segment = chunk.view().acquire(size_32);
    ASSERT_TRUE(SegmentChunkPoolView{segment}.allocate(32));
    EXPECT_DEATH((void)chunk.view().change_size(segment, size_96), "segment that is in use cannot get another size");
}

// Handles take 1 KiB of the first segment of 4 KiB, so there is no place for 4 KiB, but there is one for smaller sizes.
TEST(SegmentPool, SegmentWithoutPlaceIsSkipped) {
    constexpr PoolSize size_4096 = PoolSize::create(12, false);
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, small};
    SegmentPoolView view = chunk.view();
    auto* first = (SegmentChunkPool*)chunk.memory;
    SegmentChunkPool* second = view.acquire(size_4096);
    EXPECT_EQ(second, first + 1);
    view.release(second);
    // now both are in the list, the second one goes first
    for (uint32 i = 1; i < 8; i++) {
        EXPECT_NE(view.acquire(size_4096), nullptr);
    }
    EXPECT_EQ(view.acquire(size_4096), nullptr);
    EXPECT_EQ(view.num_used(), 7u);
    EXPECT_EQ(view.acquire(size_1024), first);
    EXPECT_EQ(first->range.first, 1u);
    EXPECT_EQ(view.acquire(size_1024), nullptr);
}

// Something may be reserved behind the handles. Neither segments nor the pool touch it.
TEST(SegmentPool, ReservedMemory) {
    for (uint64 reserved_size : {64, 512, 3072, 3073, 9000}) {
        SegmentPoolRoot root;
        SegmentPoolChunkConfig config = small;
        config.reserved_size = reserved_size;
        SegmentPoolChunk chunk{&root, config};
        char* reserved = chunk.memory + 1024;
        std::memset(reserved, 0x5a, reserved_size);
        uint32 num_segments = 0;
        while (SegmentChunkPool* segment = chunk.view().acquire(size_96)) {
            while (void* ptr = SegmentChunkPoolView{segment}.allocate(96)) {
                ASSERT_GE((char*)ptr, reserved + reserved_size);
                std::memset(ptr, 1, 96);
            }
            num_segments++;
        }
        EXPECT_EQ(num_segments, 8 - (1024 + reserved_size) / 4096);
        EXPECT_TRUE(std::all_of(reserved, reserved + reserved_size, [](char byte) { return byte == 0x5a; }));
    }
}

namespace {
    struct Retired {
        SegmentChunkPool* segment;
        void* chunk;

        bool operator==(const Retired&) const = default;
    };

    // gives chunks back to their segments, returns them in the order of the list
    std::vector<Retired> reclaim(SegmentPoolView pool, uint64 max_chunks, bool expect_finished) {
        std::vector<Retired> reclaimed;
        uint64 rest = max_chunks;
        const bool finished = reclaim_chunks(pool, rest, [&](SegmentChunkPool* segment, void* chunk) {
            reclaimed.push_back({segment, chunk});
            SegmentChunkPoolView{segment}.put(chunk);
        });
        EXPECT_EQ(finished, expect_finished);
        EXPECT_EQ(rest, max_chunks - reclaimed.size());
        // the pool stays retired until nothing is left
        EXPECT_EQ(pool.pool->chunk.retired.retired(), !finished);
        EXPECT_FALSE(finished && (pool.pool->postponed || pool.pool->chunk.retired.raw));
        return reclaimed;
    }

    constexpr uint64 no_limit = ~uint64{};
}

TEST(SegmentPool, RetireAndReclaim) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, with_shadow(small)};
    SegmentPoolView view = chunk.view();
    SegmentChunkPoolView a{view.acquire(size_96)};
    SegmentChunkPoolView b{view.acquire(size_1024)};
    void* a1 = a.allocate(96);
    void* a2 = a.allocate(90);
    void* a3 = a.allocate(96);
    void* b1 = b.allocate(1000);

    // one list for all segments
    EXPECT_FALSE(retire_chunk(view, a1, 96, size_96).retired());
    EXPECT_TRUE(retire_chunk(view, a2, 90, size_96).retired());
    EXPECT_TRUE(retire_chunk(view, b1, 1000, size_1024).retired());
    EXPECT_EQ(a.num_used(), 3u);
    EXPECT_EQ(b.num_used(), 1u);

    EXPECT_EQ(reclaim(view, 1, false), (std::vector<Retired>{{b.segment, b1}}));
    EXPECT_TRUE(b.empty());
    EXPECT_EQ(a.num_used(), 3u);
    // the pool is still retired, so it is enough to add a chunk, it waits until the rest is over
    EXPECT_TRUE(retire_chunk(view, a3, 96, size_96).retired());
    EXPECT_EQ(reclaim(view, no_limit, true), (std::vector<Retired>{{a.segment, a2}, {a.segment, a1}, {a.segment, a3}}));
    EXPECT_TRUE(a.empty());

    // the last one that was given back goes first
    EXPECT_EQ(a.allocate(96), a3);
    EXPECT_EQ(a.allocate(96), a1);
    EXPECT_EQ(a.allocate(96), a2);
    EXPECT_FALSE(retire_chunk(view, a1, 96, size_96).retired());
}

// The limit ends at every place of a list, before and after new chunks have arrived.
TEST(SegmentPool, ReclaimInParts) {
    constexpr PoolSize sizes[] = {size_32, size_96, size_1024};
    constexpr uint32 num_chunks = 12;
    for (uint32 first_part = 0; first_part <= num_chunks; first_part++) {
        for (uint32 part = 1; part <= num_chunks; part++) {
            for (uint32 num_new : {0, 1, 5}) {
                SCOPED_TRACE(testing::Message() << first_part << " " << part << " " << num_new);
                SegmentPoolRoot root;
                SegmentPoolChunk chunk{&root, with_shadow(small)};
                SegmentPoolView view = chunk.view();
                SegmentChunkPoolView segments[] = {{view.acquire(sizes[0])}, {view.acquire(sizes[1])}, {view.acquire(sizes[2])}};
                std::vector<Retired> allocated;
                for (uint32 i = 0; i < num_chunks + num_new; i++) {
                    SegmentChunkPoolView segment = segments[i % 3];
                    if (segment.full()) {
                        segment = segments[0];
                    }
                    allocated.push_back({segment.segment, segment.allocate(32)});
                }
                auto retire = [&](uint32 i) {
                    auto [segment, ptr] = allocated[i];
                    EXPECT_EQ(retire_chunk(view, ptr, 32, SegmentChunkPoolView{segment}.size()).retired(), i > 0);
                };
                for (uint32 i = 0; i < num_chunks; i++) {
                    retire(i);
                }
                std::vector<Retired> expected{allocated.rend() - num_chunks, allocated.rend()};
                expected.insert(expected.end(), allocated.rbegin(), allocated.rend() - num_chunks);

                std::vector<Retired> reclaimed = reclaim(view, first_part, first_part == num_chunks);
                if (first_part == num_chunks) {
                    EXPECT_EQ(reclaimed.size(), num_chunks);
                    continue;
                }
                for (uint32 i = num_chunks; i < num_chunks + num_new; i++) {
                    retire(i);
                }
                while (reclaimed.size() < expected.size()) {
                    const uint64 left = expected.size() - reclaimed.size();
                    std::vector<Retired> next = reclaim(view, part, left <= part);
                    ASSERT_EQ(next.size(), std::min<uint64>(part, left));
                    reclaimed.insert(reclaimed.end(), next.begin(), next.end());
                }
                EXPECT_EQ(reclaimed, expected);
                for (SegmentChunkPoolView segment : segments) {
                    EXPECT_TRUE(segment.empty());
                }
            }
        }
    }
}

// Reference: which allocations are alive. Segments are used again and again for other sizes, chunks of the rca start over.
static void test_random_operations(const PoolConfig& sizes, const SegmentPoolChunkConfig& config, uint32 num_chunks, uint64 max_size) {
    std::minstd_rand random{42};
    SegmentPoolUser user{sizes, num_chunks, config};
    std::vector<Allocation> allocations;
    std::map<SegmentChunkPool*, uint32> num_used;
    uint64 num_retired = 0;
    uint64 num_failures = 0;

    auto segment_of = [&](void* ptr) { return user.find(ptr)->view().segment(ptr); };
    for (uint32 i = 0; i < 60000; i++) {
        // phases: the pools become full, then almost empty
        const uint32 allocate_percent = i / 4000 % 2 ? 35 : 65;
        if (random() % 100 < allocate_percent) {
            const uint64 size = 1 + random() % (random() % 4 ? max_size / 16 : max_size);
            const uint64 alignment = random() % 4 ? 1 : uint64{1} << random() % 9;
            const PoolSize pool_size = sizes.find(size, alignment);
            if (!pool_size) {
                continue;
            }
            auto* ptr = (char*)user.allocate(size, alignment);
            if (!ptr) {
                num_failures++;
                continue;
            }
            ASSERT_TRUE(is_aligned(ptr, alignment));
            SegmentPoolChunk* chunk = user.find(ptr);
            ASSERT_GE(ptr, chunk->memory + chunk->view().layout().taken_size());
            SegmentChunkPool* segment = segment_of(ptr);
            ASSERT_TRUE(SegmentChunkPoolView{segment}.size() == pool_size);
            ASSERT_EQ(++num_used[segment], SegmentChunkPoolView{segment}.num_used());
            allocations.push_back({ptr, size, alignment, (char)random()});
            allocations.back().fill();
        } else if (!allocations.empty()) {
            std::swap(allocations[random() % allocations.size()], allocations.back());
            const Allocation allocation = allocations.back();
            allocations.pop_back();
            ASSERT_TRUE(allocation.intact());
            if (random() % 2) {
                num_used[segment_of(allocation.ptr)]--;
                user.deallocate(allocation.ptr, allocation.size, allocation.alignment);
            } else {
                // counted as used until it is reclaimed
                user.retire(allocation.ptr, allocation.size, allocation.alignment);
                num_retired++;
            }
        }
        if (random() % 64 == 0) {
            // a part of what is retired, it is not known which chunks these are
            const uint64 max_chunks = random() % 40;
            const uint64 num_reclaimed = user.reclaim(max_chunks);
            ASSERT_EQ(num_reclaimed, std::min(num_retired, max_chunks));
            num_retired -= num_reclaimed;
            uint64 num_chunks = 0;
            for (auto& [segment, count] : num_used) {
                const uint32 left = SegmentChunkPoolView{segment}.num_used();
                ASSERT_LE(left, count);
                num_chunks += count = left;
            }
            ASSERT_EQ(num_chunks, allocations.size() + num_retired);
        }
        if (random() % 128 == 0) {
            ASSERT_EQ(user.reclaim(), num_retired);
            num_retired = 0;
            num_used.clear();
            for (const Allocation& allocation : allocations) {
                num_used[segment_of(allocation.ptr)]++;
            }
            uint32 num_segments = 0;
            for (SegmentPoolChunk* chunk : user.chunks) {
                num_segments += chunk->view().num_used();
            }
            ASSERT_EQ(num_segments, num_used.size());
            for (auto [segment, count] : num_used) {
                ASSERT_EQ(SegmentChunkPoolView{segment}.num_used(), count);
            }
        }
    }
    for (const Allocation& allocation : allocations) {
        ASSERT_TRUE(allocation.intact());
        user.deallocate(allocation.ptr, allocation.size, allocation.alignment);
    }
    EXPECT_EQ(user.reclaim(), num_retired);
    EXPECT_TRUE(user.empty());
    EXPECT_GT(num_failures, 0u);
    EXPECT_GT(user.num_emptied, 1u);
    EXPECT_GT(user.num_acquired, 100u);
}

TEST(SegmentPool, RandomOperations) {
    for (bool shadow : {false, true}) {
        SCOPED_TRACE(shadow);
        test_random_operations({12, 12, 14}, {17, 14, 0, shadow}, 3, 4096);
        test_random_operations({10, 0, 12}, {15, 12, 512, shadow}, 4, 1024);
        test_random_operations({0, 12, 13}, {16, 13, 64, shadow}, 4, 3072);
        test_random_operations({14, 14, 15}, {18, 15, 0, shadow}, 3, 1 << 14);
        test_random_operations({9, 9, 10}, {13, 10, 0, shadow}, 8, 512); // handles take a whole segment
        test_random_operations({9, 9, 12}, {12, 12, 0, shadow}, 16, 512); // one segment
    }
}

TEST(SegmentPoolDeathTest, InvalidFree) {
    const char* no_allocation = "invalid free: there is no allocation of a pool at this address";
    for (bool shadow : {false, true}) {
        SegmentPoolRoot root;
        // handles take the first segment and a half of the second one
        SegmentPoolChunk chunk{&root, {.chunk_size_log2 = 16, .segment_size_log2 = 12, .reserved_size = 4096, .with_shadow = shadow}};
        SegmentPoolView view = chunk.view();
        SegmentChunkPoolView segment{view.acquire(size_96)};
        SegmentChunkPoolView released{view.acquire(size_96)};
        auto* ptr = (char*)segment.allocate(80);
        auto* freed = (char*)segment.allocate(80);
        void* old = released.allocate(80);
        ASSERT_EQ(released.memory(), chunk.memory + 2 * 4096);
        segment.deallocate(freed, 80, size_96);
        released.deallocate(old, 80, size_96);
        view.release(released.segment);

        for (bool retire : {false, true}) {
            auto free = [&](void* ptr, uint64 size = 80, PoolSize pool_size = size_96) {
                retire ? (void)retire_chunk(view, ptr, size, pool_size)
                    : SegmentChunkPoolView{view.segment(ptr)}.deallocate(ptr, size, pool_size);
            };
            EXPECT_DEATH(free(chunk.memory), no_allocation);
            EXPECT_DEATH(free(chunk.memory + 128), no_allocation);
            EXPECT_DEATH(free(chunk.memory + 4096), no_allocation);
            EXPECT_DEATH(free(ptr - 96), no_allocation);
            EXPECT_DEATH(free(ptr + 32), no_allocation);
            EXPECT_DEATH(free(ptr + 1), no_allocation);
            EXPECT_DEATH(free(old), no_allocation);
            EXPECT_DEATH(free(chunk.memory + 5 * 4096), no_allocation); // the segment was never used
            EXPECT_DEATH(free(chunk.memory + 4096 + 42 * 96), no_allocation);
            EXPECT_DEATH(free(ptr, 80, size_32), "allocated with another size or alignment");
            EXPECT_DEATH(free(ptr, 80, size_1024), "allocated with another size or alignment");
            if (shadow) {
                EXPECT_DEATH(free(ptr, 81), "size mismatch");
                EXPECT_DEATH(free(freed), "double free");
            }
        }
        // chunks that were never used
        EXPECT_DEATH(segment.deallocate(ptr + 192, 80, size_96), no_allocation);
        if (shadow) {
            EXPECT_DEATH((void)retire_chunk(view, ptr + 192, 80, size_96), "invalid free: there is no allocation at this address");
        }
    }
}

// Without the shadow a free by another thread cannot be compared with others, the owner finds out during reclamation. It does not matter if
// the list is processed at once or in parts.
TEST(SegmentPoolDeathTest, DoubleRetireWithoutShadow) {
    for (uint64 part : {uint64{1}, uint64{2}, uint64{4}, no_limit}) {
        for (uint32 num_before : {0, 3}) {
            for (uint32 num_between : {0, 1, 5}) {
                SCOPED_TRACE(testing::Message() << part << " " << num_before << " " << num_between);
                SegmentPoolUser user{{12, 12, 12}, 1, small};
                // two segments
                std::vector<std::pair<void*, uint64>> allocated;
                for (uint32 i = 0; i < 20; i++) {
                    const uint64 size = i % 2 ? 96 : 32;
                    allocated.push_back({user.allocate(size, 32), size});
                }
                auto retire = [&](uint32 i) { user.retire(allocated[i].first, allocated[i].second, 32); };
                for (uint32 i = 0; i < num_before; i++) {
                    retire(10 + i);
                }
                retire(0);
                for (uint32 i = 0; i < num_between; i++) {
                    retire(1 + i);
                }
                retire(0);
                EXPECT_DEATH({
                    while (user.reclaim(part)) {}
                }, "more chunks are freed than allocated");
            }
        }
    }
}

// The first free is a part of the list that was left for later, the second one comes meanwhile.
TEST(SegmentPoolDeathTest, DoubleRetireWhileRestIsPostponed) {
    for (uint32 num_new : {0, 1, 5}) {
        for (uint32 victim = 0; victim < 4; victim++) {
            SCOPED_TRACE(testing::Message() << num_new << " " << victim);
            SegmentPoolUser user{{12, 12, 12}, 1, small};
            std::vector<void*> ptrs;
            for (uint32 i = 0; i < 20; i++) {
                ptrs.push_back(user.allocate(96, 32));
            }
            for (uint32 i = 0; i < 6; i++) {
                user.retire(ptrs[i], 96, 32);
            }
            // the first four are left
            ASSERT_EQ(user.reclaim(2), 2u);
            for (uint32 i = 0; i < num_new; i++) {
                user.retire(ptrs[10 + i], 96, 32);
            }
            user.retire(ptrs[victim], 96, 32);
            EXPECT_DEATH({
                while (user.reclaim(3)) {}
            }, "more chunks are freed than allocated");
        }
    }
}

// The first free is reclaimed and the chunk is used again when the owner comes to the second one.
TEST(SegmentPoolDeathTest, DoubleRetireAndReuseBetweenParts) {
    SegmentPoolUser user{{12, 12, 12}, 1, small};
    void* ptrs[4];
    for (void*& ptr : ptrs) {
        ptr = user.allocate(96, 32);
    }
    user.retire(ptrs[0], 96, 32);
    user.retire(ptrs[1], 96, 32);
    user.retire(ptrs[0], 96, 32);
    ASSERT_EQ(user.reclaim(1), 1u);
    ASSERT_EQ(user.allocate(96, 32), ptrs[0]);
    for (void* content : {(void*)nullptr, ptrs[2], (void*)0x123456}) {
        *(void**)ptrs[0] = content;
        EXPECT_DEATH(user.reclaim(), "more chunks are freed than allocated") << content;
    }
    // looks like a link, but leads outside of the pool
    *(void**)ptrs[0] = (void*)~uint64{};
    EXPECT_DEATH(user.reclaim(), "list of retired chunks is broken");
}

TEST(SegmentPoolDeathTest, Misuse) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, small};
    SegmentPoolView view = chunk.view();
    SegmentChunkPoolView segment{view.acquire(size_96)};
    EXPECT_DEATH((void)reclaim(view, no_limit, true), "resource that is not retired");
    void* ptr = segment.allocate(96);
    EXPECT_DEATH(view.release(segment.segment), "release of a segment that is in use");
    segment.deallocate(ptr, 96, size_96);
    view.release(segment.segment);
    EXPECT_ASSERT(view.release(segment.segment), "the segment is already released");
}

// The pool cannot become empty while something is retired or left for later.
TEST(SegmentPoolDeathTest, ReleaseOfRetiredChunks) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, small};
    SegmentPoolView view = chunk.view();
    SegmentChunkPoolView segment{view.acquire(size_96)};
    void* first = segment.allocate(96);
    void* second = segment.allocate(96);
    (void)retire_chunk(view, first, 96, size_96);
    (void)retire_chunk(view, second, 96, size_96);
    EXPECT_ASSERT({
        segment.put(second);
        segment.put(first);
        view.release(segment.segment);
    }, "more chunks are freed than allocated");
    (void)reclaim(view, 1, false);
    EXPECT_ASSERT({
        segment.put(first);
        view.release(segment.segment);
    }, "more chunks are freed than allocated");
    (void)reclaim(view, no_limit, true);
    view.release(segment.segment);
    EXPECT_TRUE(view.empty());
}

TEST(SegmentPoolDeathTest, UnusedMemoryIsPoisoned) {
    if constexpr (conf_asan_enabled) {
        SegmentPoolRoot root;
        SegmentPoolChunk chunk{&root, small};
        SegmentPoolView view = chunk.view();
        volatile char* memory = chunk.memory;
        EXPECT_DEATH(memory[1024] = 1, "use-after-poison");
        EXPECT_DEATH(memory[7 * 4096] = 1, "use-after-poison");
        SegmentChunkPoolView segment{view.acquire(size_96)};
        EXPECT_DEATH(memory[11 * 96] = 1, "use-after-poison");
        void* a = segment.allocate(96);
        void* b = segment.allocate(96);
        memory[11 * 96] = 1;
        (void)retire_chunk(view, a, 96, size_96);
        (void)retire_chunk(view, b, 96, size_96);
        // the owner reads the links
        EXPECT_EQ(load_retired_link(b), a);
        EXPECT_DEATH(memory[11 * 96 + 8] = 1, "use-after-poison");
        EXPECT_DEATH(memory[11 * 96 + 95] = 1, "use-after-poison");
        EXPECT_EQ(reclaim(view, no_limit, true).size(), 2u);
        // links of the previous size are poisoned
        view.release(segment.segment);
        segment = {view.acquire(size_1024)};
        EXPECT_DEATH(memory[11 * 96] = 1, "use-after-poison");
        EXPECT_EQ(segment.allocate(1024), chunk.memory + 1024);
        memory[1024] = 1;
        memory[2047] = 1;
        EXPECT_DEATH(memory[2048] = 1, "use-after-poison");
    }
}

// The record must be changed before the chunk is given back, see the same test of an arena.
TEST(SegmentPool, ShadowIsUpdatedBeforeMemoryIsGivenBack) {
    if (!can_trace_children()) {
        GTEST_SKIP() << "the system does not permit to trace a child";
    }
    struct Shared {
        alignas(4096) char memory[2 * 4096];
        SegmentPool handle;
        AllocRecord records[2 * 4096 / 32];
    };
    auto* shared = (Shared*)mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    ASSERT_NE(shared, MAP_FAILED);
    SegmentPoolRoot root;
    for (bool retire : {false, true}) {
        SegmentPoolView pool = SegmentPoolView::create(Memory::from(&shared->handle), {
            .owner = &root,
            .type = 0,
            .memory = shared->memory,
            .memory_size = sizeof(shared->memory),
            .segment_size_log2 = 12,
            .shadow = Memory::from(shared->records, sizeof(shared->records)),
        });
        SegmentChunkPoolView segment{pool.acquire(size_96)};
        void* ptr = segment.allocate(80);
        const AllocRecord& record = shared->records[subptr(ptr, shared->memory) / 32];
        ASSERT_EQ(record.state, AllocState::InUse);
        auto free = [&] {
            retire ? (void)retire_chunk(pool, ptr, 80, size_96) : segment.deallocate(ptr, 80, size_96);
            return true;
        };
        auto given_back = [&] { return segment.segment->free || shared->handle.chunk.retired.raw; };
        uint64 num_steps = 0;
        uint64 num_steps_between = 0;
        uint64 num_violations = 0;
        StepResult result = run_steps(free, ~uint64{}, num_steps, [&] {
            const bool recorded = record.state == AllocState::Freed;
            num_steps_between += recorded && !given_back();
            num_violations += given_back() && !recorded;
        });
        EXPECT_EQ(result, StepResult::Finished);
        EXPECT_GT(num_steps_between, 0u);
        EXPECT_EQ(num_violations, 0u);
        EXPECT_TRUE(given_back());
    }
    unpoison_memory(shared->memory, sizeof(shared->memory));
    munmap(shared, sizeof(Shared));
}

// The owner allocates memory of several sizes and passes it to other threads, they verify the content and retire it. Segments and chunks of
// the rca are used again meanwhile. Nothing but retire-reclaim synchronizes these threads with the owner, so tsan verifies its memory
// orders: the slots are acquire-release only on the way from the owner.
static void test_concurrent_retire(bool shadow) {
    constexpr uint32 num_retiring = 4;
    constexpr uint32 num_slots = 64;
    constexpr uint64 num_allocations = 300000;

    // stored at the beginning of an allocation
    struct Content {
        uint64* values() {
            return (uint64*)this + 2;
        }

        uint64 num_values() const {
            return size / 8 - 2;
        }

        uint64 size;
        uint64 value;
    };

    SegmentPoolUser user{{10, 10, 12}, 3, with_shadow(small, shadow)};
    std::atomic<Content*> slots[num_slots]{};
    std::atomic<bool> done{false};
    uint64 num_reclaimed = 0;

    run_threads(num_retiring + 1, [&](uint thread) {
        std::minstd_rand random{thread + 1};
        if (thread < num_retiring) {
            while (true) {
                const bool stop = done.load(std::memory_order_acquire);
                bool found = false;
                for (auto& slot : slots) {
                    Content* content = slot.exchange(nullptr, std::memory_order_acquire);
                    if (!content) {
                        continue;
                    }
                    found = true;
                    const uint64 size = content->size;
                    for (uint64 i = 0; i < content->num_values(); i++) {
                        ASSERT_EQ(content->values()[i], content->value);
                    }
                    user.retire(content, size, 32);
                }
                if (stop && !found) {
                    return;
                }
            }
        }

        TimeLimit limit;
        for (uint64 i = 0; i < num_allocations;) {
            const uint64 size = 16 + random() % (random() % 8 ? 16 : 126) * 8;
            auto* content = (Content*)user.allocate(size, 32);
            if (!content) {
                num_reclaimed += user.reclaim(1 + random() % 64);
                if (!limit.wait()) {
                    break;
                }
                continue;
            }
            content->size = size;
            content->value = i;
            for (uint64 j = 0; j < content->num_values(); j++) {
                content->values()[j] = i;
            }
            i++;
            auto& slot = slots[random() % num_slots];
            if (slot.load(std::memory_order_relaxed)) {
                user.deallocate(content, size, 32);
            } else {
                slot.store(content, std::memory_order_release);
            }
            if (random() % 256 == 0) {
                // all or a part
                num_reclaimed += random() % 2 ? user.reclaim() : user.reclaim(random() % 32);
            }
        }
        done.store(true, std::memory_order_release);
        limit = {};
        do {
            num_reclaimed += user.reclaim();
        } while (!user.empty() && limit.wait());
    });
    EXPECT_TRUE(user.empty()) << "memory is lost";
    EXPECT_GT(num_reclaimed, 1000u);
    EXPECT_GT(user.num_acquired, 100u);
    EXPECT_GT(user.num_emptied, 1u);
    for (SegmentPoolChunk* chunk : user.chunks) {
        EXPECT_EQ(chunk->pool.chunk.retired.raw, 0u);
    }
}

TEST(SegmentPool, ConcurrentRetire) {
    test_concurrent_retire(false);
}

TEST(SegmentPool, ConcurrentRetireWithShadow) {
    test_concurrent_retire(true);
}

// Two chunks in the only segment, both are always freed by other threads. So the segment is reclaimed while the second one is being
// retired, and it becomes empty as soon as the second one arrives: it is released and used for another size at once.
TEST(SegmentPool, SegmentIsReusedRightAfterRetire) {
    constexpr uint64 num_rounds = 100000;
    SegmentPoolUser user{{9, 9, 10}, 1, {.chunk_size_log2 = 10, .segment_size_log2 = 10, .with_shadow = true}};
    struct alignas(conf_cacheline) Slot {
        std::atomic<void*> ptr;
        uint64 size;
    };
    Slot slots[2]{};
    std::atomic<bool> done{false};
    run_threads(3, [&](uint thread) {
        if (thread < 2) {
            while (!done.load(std::memory_order_relaxed)) {
                if (void* ptr = slots[thread].ptr.exchange(nullptr, std::memory_order_acquire)) {
                    user.retire(ptr, slots[thread].size, 32);
                }
            }
            return;
        }
        TimeLimit limit;
        for (uint64 i = 0; i < num_rounds; i++) {
            const uint64 size = 32 + i % 8 * 32;
            for (Slot& slot : slots) {
                void* ptr = user.allocate(size, 32);
                ASSERT_NE(ptr, nullptr);
                slot.size = size;
                slot.ptr.store(ptr, std::memory_order_release);
            }
            for (uint64 spins = 1; !user.empty(); spins++) {
                user.reclaim(1 + spins % 2);
                if (spins % 1024 == 0 && !limit.wait()) {
                    done.store(true, std::memory_order_relaxed);
                    FAIL() << "the memory is not freed";
                }
            }
        }
        done.store(true, std::memory_order_relaxed);
        EXPECT_GE(user.num_acquired, num_rounds);
    });
}
