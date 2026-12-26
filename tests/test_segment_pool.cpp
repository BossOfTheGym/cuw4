#include "cuw4/core/segment_retire.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <random>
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

    // 8 segments of 4 KiB, handles take a part of the first one
    constexpr SegmentPoolChunkConfig small{.chunk_size_log2 = 15, .segment_size_log2 = 12};
    constexpr uint64 small_handles = 8 * conf_segment_handle_size;
    constexpr uint32 small_first_96 = (small_handles + 95) / 96;
    static_assert(small_handles <= 3072);

    SegmentPoolChunkConfig with_shadow(SegmentPoolChunkConfig config, bool with_shadow = true) {
        config.with_shadow = with_shadow;
        return config;
    }

    // Chunks that go to the same retire slot. Those in between stay in use.
    std::vector<void*> allocate_for_one_slot(SegmentChunkPoolView segment, uint32 count, uint64 size) {
        std::vector<void*> ptrs;
        for (uint32 i = 0; i < count * conf_retire_slots; i++) {
            void* ptr = segment.allocate(size);
            if (i % conf_retire_slots == 0) {
                ptrs.push_back(ptr);
            }
        }
        return ptrs;
    }

    // the slot of the pool that is retired, there is exactly one
    RetireSlot* reclaim_slot(SegmentPoolView pool) {
        RetiredSlots slots = reclaim_slots(pool);
        RetireSlot* slot = slots.pop();
        EXPECT_EQ(slots.pop(), nullptr);
        return slot;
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
    EXPECT_FALSE(chunk.pool.retired.retired());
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
    EXPECT_FALSE(create([](SegmentPoolConfig& config) { config.reserved_size = 4 * 4096 - 4 * conf_segment_handle_size; }));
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
        EXPECT_EQ(segment->range.first, index ? 0u : small_first_96);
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

// Nothing is left of the previous size.
TEST(SegmentPool, AnotherSize) {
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

        // handles are in the first one, so it is skipped although it was released later
        view.release(second);
        view.release(first);
        ASSERT_EQ(view.acquire(size_4096), second);
        EXPECT_EQ(view.num_used(), 1u);

        SegmentChunkPoolView segment{second};
        EXPECT_EQ(segment.size(), size_4096);
        EXPECT_EQ(second->shared_range.end, 1u);
        void* ptr = segment.allocate(4000);
        EXPECT_EQ(ptr, chunk.memory + 4096);
        EXPECT_TRUE(segment.full());
        segment.deallocate(ptr, 4000, size_4096);
        view.release(second);
        ASSERT_EQ(view.acquire(size_1024), second);
        EXPECT_EQ(segment.allocate(1024), chunk.memory + 4096);
        ASSERT_EQ(view.acquire(size_32), first);
        EXPECT_TRUE(SegmentChunkPoolView{first}.allocate(32));
    }
}

// Handles take a part of the first segment, so there is no place for 4 KiB, but there is one for smaller sizes.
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
    EXPECT_EQ(first->range.first, (small_handles + 1023) / 1024);
    EXPECT_EQ(view.acquire(size_1024), nullptr);
}

// Something may be reserved behind the handles. Neither segments nor the pool touch it.
TEST(SegmentPool, ReservedMemory) {
    for (uint64 reserved_size : {uint64{64}, uint64{512}, 4096 - small_handles, 4097 - small_handles, uint64{9000}}) {
        SegmentPoolRoot root;
        SegmentPoolChunkConfig config = small;
        config.reserved_size = reserved_size;
        SegmentPoolChunk chunk{&root, config};
        char* reserved = chunk.memory + small_handles;
        std::memset(reserved, 0x5a, reserved_size);
        uint32 num_segments = 0;
        while (SegmentChunkPool* segment = chunk.view().acquire(size_96)) {
            while (void* ptr = SegmentChunkPoolView{segment}.allocate(96)) {
                ASSERT_GE((char*)ptr, reserved + reserved_size);
                std::memset(ptr, 1, 96);
            }
            num_segments++;
        }
        EXPECT_EQ(num_segments, 8 - (small_handles + reserved_size) / 4096);
        EXPECT_TRUE(std::all_of(reserved, reserved + reserved_size, [](char byte) { return byte == 0x5a; }));
    }
}

TEST(SegmentPool, RetireAndReclaim) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, with_shadow(small)};
    SegmentPoolView view = chunk.view();
    SegmentChunkPoolView a{view.acquire(size_96)};
    SegmentChunkPoolView b{view.acquire(size_1024)};
    const std::vector<void*> a_ptrs = allocate_for_one_slot(a, 3, 90);
    void* a1 = a_ptrs[0];
    void* a2 = a_ptrs[1];
    void* a3 = a_ptrs[2];
    const uint32 num_others = a.num_used() - 3;
    void* b1 = b.allocate(1000);

    EXPECT_FALSE(retire_chunk(view, a1, 90, size_96).retired());
    EXPECT_TRUE(retire_chunk(view, a2, 90, size_96).retired());  // the slot is retired
    EXPECT_TRUE(retire_chunk(view, b1, 1000, size_1024).retired()); // the pool is retired
    EXPECT_EQ(a.num_used(), 3 + num_others);

    RetiredSlots slots = reclaim_slots(view);
    EXPECT_FALSE(chunk.pool.retired.retired());
    RetireSlot* b_slot = slots.pop();
    EXPECT_EQ(view.segment_of(b_slot), b.segment);
    EXPECT_EQ(b_slot->next_retired, nullptr);
    EXPECT_EQ(reclaim_chunks(b, b_slot), 1u);
    EXPECT_TRUE(b.empty());
    // the pool is not retired anymore but the slot is, so it is enough to add a chunk
    EXPECT_TRUE(retire_chunk(view, a3, 90, size_96).retired());
    RetireSlot* a_slot = slots.pop();
    EXPECT_EQ(view.segment_of(a_slot), a.segment);
    EXPECT_EQ(slots.pop(), nullptr);
    EXPECT_EQ(reclaim_chunks(a, a_slot), 3u);
    EXPECT_EQ(a.num_used(), num_others);
    EXPECT_FALSE(a_slot->retired.retired());

    // the last one that was retired goes first
    EXPECT_EQ(a.allocate(90), a3);
    EXPECT_EQ(a.allocate(90), a2);
    EXPECT_EQ(a.allocate(90), a1);
    EXPECT_FALSE(retire_chunk(view, a1, 90, size_96).retired());
}

// Neighbouring chunks go to different slots, each slot is retired and reclaimed by itself. The segment is empty after the last one.
TEST(SegmentPool, SlotsOfSegment) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, small};
    SegmentPoolView view = chunk.view();
    (void)view.acquire(size_1024); // the next segment has no handles before its chunks
    SegmentChunkPoolView segment{view.acquire(size_32)};
    constexpr uint32 num_rounds = 3;
    for (uint32 round = 0; round < 2; round++) {
        for (uint32 i = 0; i < num_rounds * conf_retire_slots; i++) {
            void* ptr = segment.allocate(32);
            ASSERT_NE(ptr, nullptr);
            // the pool is retired by the first chunk, any other one either finds its slot or the pool retired
            EXPECT_EQ(retire_chunk(view, ptr, 32, size_32).retired(), i > 0) << i;
        }
        uint32 num_slots = 0;
        RetiredSlots slots = reclaim_slots(view);
        while (RetireSlot* slot = slots.pop()) {
            EXPECT_FALSE(segment.empty());
            ASSERT_EQ(view.segment_of(slot), segment.segment);
            EXPECT_EQ(slot, segment.slot(conf_retire_slots - 1 - num_slots)); // the last one that was retired goes first
            EXPECT_EQ(reclaim_chunks(segment, slot), num_rounds);
            num_slots++;
        }
        EXPECT_EQ(num_slots, conf_retire_slots);
        EXPECT_TRUE(segment.empty());
        // start over: chunks that were never used are given out in their order
        view.release(segment.segment);
        ASSERT_EQ(view.acquire(size_32), segment.segment);
    }
}

TEST(SegmentPool, RetiredChunkList) {
    constexpr uint32 max = RetiredChunkList::max_number;
    auto expect_equal = [](const RetiredChunkList& a, const RetiredChunkList& b) {
        EXPECT_EQ(a.empty, b.empty);
        EXPECT_EQ(a.counted, b.counted);
        EXPECT_EQ(a.head, b.head);
        EXPECT_EQ(a.tail, b.tail);
        EXPECT_EQ(a.count, b.count);
    };
    auto push = [&](RetiredChunkList list, uint32 number, bool suspected = false) {
        const RetiredChunkList result = list.push(number, suspected);
        EXPECT_NE(result.data(), 0u);
        EXPECT_LE(result.data(), ~uint64{} >> 1); // the flag has to fit
        expect_equal(RetiredChunkList::from_data(result.data()), result);
        return result;
    };
    const auto empty = RetiredChunkList::from_data(0);
    EXPECT_TRUE(empty.empty);
    EXPECT_EQ(empty.data(), 0u);

    for (uint32 number : {0u, 1u, 77u, max}) {
        const RetiredChunkList one = push(empty, number);
        expect_equal(one, {.empty = false, .counted = true, .head = number, .tail = number, .count = 1});
        expect_equal(push(one, 5), {.empty = false, .counted = true, .head = 5, .tail = number, .count = 2});
        expect_equal(push(push(one, 5), max), {.empty = false, .counted = true, .head = max, .tail = number, .count = 3});
        // once the count is lost it does not come back
        const RetiredChunkList not_counted{.empty = false, .head = number};
        expect_equal(push(empty, number, true), not_counted);
        expect_equal(push(push(empty, 5), number, true), not_counted);
        expect_equal(push(push(empty, 5, true), number), not_counted);
    }

    // numbers that do not fit
    const RetiredChunkList full{.empty = false, .counted = true, .head = 1, .tail = max, .count = max};
    expect_equal(RetiredChunkList::from_data(full.data()), full);
    expect_equal(push(full, 0), {.empty = false, .head = 0});
    for (uint32 number : {max + 1, uint32{1} << 25}) {
        expect_equal(push(empty, number), {.empty = false, .head = number});
        expect_equal(push(push(empty, number), 3), {.empty = false, .head = 3});
    }
}

// The time of a reclaim does not depend on the number of chunks: only the first and the last one are used.
TEST(SegmentPool, ReclaimDoesNotReadChunks) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, small};
    SegmentPoolView view = chunk.view();
    (void)view.acquire(size_1024); // handles leave too little of the first segment
    SegmentChunkPoolView segment{view.acquire(size_96)};
    const std::vector<void*> ptrs = allocate_for_one_slot(segment, 10, 96);
    const uint32 num_others = segment.num_used() - 10;
    for (void* ptr : ptrs) {
        std::memset(ptr, 0xff, 96);
    }
    segment.deallocate(ptrs[9], 96, size_96);
    for (uint32 i = 0; i < 9; i++) {
        (void)retire_chunk(view, ptrs[i], 96, size_96);
    }
    // a list that is not whole is noticed only by someone who walks through it
    void* link = load_chunk_link(ptrs[4]);
    store_chunk_link(ptrs[4], nullptr);
    RetireSlot* slot = reclaim_slot(view);
    ASSERT_EQ(view.segment_of(slot), segment.segment);
    EXPECT_EQ(reclaim_chunks(segment, slot), 9u);
    EXPECT_EQ(segment.num_used(), num_others);
    store_chunk_link(ptrs[4], link);
    for (uint32 i = 9; i-- > 0;) {
        ASSERT_EQ(segment.allocate(96), ptrs[i]);
    }
    EXPECT_EQ(segment.allocate(96), ptrs[9]);
    EXPECT_TRUE(segment.segment->free == nullptr);
}

// The program leaves anything it wants in the memory it frees.
TEST(SegmentPool, RetiredChunkWithAnyContent) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, small};
    SegmentPoolView view = chunk.view();
    (void)view.acquire(size_1024); // handles leave too little of the first segment
    SegmentChunkPoolView segment{view.acquire(size_96)};
    const std::vector<void*> ptrs = allocate_for_one_slot(segment, 8, 96);
    const uint32 num_others = segment.num_used() - 8;
    auto retire_all = [&](auto&& content) {
        for (void* ptr : ptrs) {
            const uint64 value = content(ptr);
            if (value) {
                std::memcpy(ptr, &value, sizeof(value));
            }
            (void)retire_chunk(view, ptr, 96, size_96);
        }
        RetireSlot* slot = reclaim_slot(view);
        const bool counted = RetiredChunkList::from_data(slot->retired.data()).counted;
        EXPECT_EQ(view.segment_of(slot), segment.segment);
        EXPECT_EQ(reclaim_chunks(segment, slot), 8u);
        EXPECT_EQ(segment.num_used(), num_others);
        std::vector<void*> allocated;
        for (uint32 i = 0; i < 8; i++) {
            allocated.push_back(segment.allocate(96));
        }
        std::sort(allocated.begin(), allocated.end());
        EXPECT_EQ(allocated, ptrs);
        return counted;
    };
    const auto memory = (uint64)segment.memory();
    for (uint32 i = 0; i < 3; i++) {
        EXPECT_TRUE(retire_all([](void*) { return 0; })) << "a mark is left in a chunk that was allocated again";
    }
    EXPECT_TRUE(retire_all([](void*) { return 1; }));
    EXPECT_TRUE(retire_all([](void*) { return ~uint64{}; }));
    EXPECT_TRUE(retire_all([](void* ptr) { return (uint64)ptr; }));
    EXPECT_TRUE(retire_all([&](void*) { return memory - 1; }));
    EXPECT_TRUE(retire_all([&](void*) { return (memory + 4096) | 1; }));
    // it looks like a mark, so the chunks are counted by the owner
    EXPECT_FALSE(retire_all([&](void*) { return memory | 1; }));
    EXPECT_FALSE(retire_all([](void* ptr) { return (uint64)ptr | 3; }));
    EXPECT_FALSE(retire_all([&](void* ptr) { return ptr == ptrs[3] ? (uint64)ptrs[5] | 1 : 7; }));
    EXPECT_TRUE(retire_all([](void*) { return 0; }));
}

// Numbers of chunks do not fit into the word.
TEST(SegmentPool, RetireInBigSegment) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, {.chunk_size_log2 = 27, .segment_size_log2 = 27}};
    SegmentPoolView view = chunk.view();
    SegmentChunkPoolView segment{view.acquire(size_32)};
    const uint32 number = segment.segment->top;
    void* first = segment.allocate(32);
    // as if all the others were given out, the next chunk of the same slot has the last number that fits or the one before
    const uint32 num_skipped = align_down(RetiredChunkList::max_number - 1 - number, conf_retire_slots) + number - segment.segment->top;
    segment.segment->top += num_skipped;
    segment.segment->num_used += num_skipped;
    const std::vector<void*> ptrs = allocate_for_one_slot(segment, 6, 32);
    for (std::vector<uint32> order : {std::vector<uint32>{0, 1}, {0, 1, 2, 3}, {5, 4, 0}, {2}}) {
        for (uint32 i : order) {
            (void)retire_chunk(view, ptrs[i], 32, size_32);
        }
        (void)retire_chunk(view, first, 32, size_32);
        RetireSlot* slot = reclaim_slot(view);
        EXPECT_EQ(view.segment_of(slot), segment.segment);
        EXPECT_EQ(reclaim_chunks(segment, slot), order.size() + 1);
        EXPECT_EQ(segment.allocate(32), first);
        for (uint32 i = order.size(); i-- > 0;) {
            EXPECT_EQ(segment.allocate(32), ptrs[order[i]]);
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
        // what is taken ends in the middle of the second segment
        constexpr uint64 reserved_size = 6144 - 16 * conf_segment_handle_size;
        SegmentPoolChunk chunk{&root, {.chunk_size_log2 = 16, .segment_size_log2 = 12, .reserved_size = reserved_size, .with_shadow = shadow}};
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

// Without the shadow a free by another thread cannot be compared with others, the owner finds out during reclamation.
TEST(SegmentPoolDeathTest, DoubleRetireWithoutShadow) {
    for (uint32 num_between : {0, 1, 5}) {
        SegmentPoolUser user{{12, 12, 12}, 1, small};
        std::vector<void*> ptrs;
        for (uint32 i = 0; i < 10; i++) {
            ptrs.push_back(user.allocate(96, 32));
        }
        user.retire(ptrs[0], 96, 32);
        for (uint32 i = 0; i < num_between; i++) {
            user.retire(ptrs[1 + i], 96, 32);
        }
        user.retire(ptrs[0], 96, 32);
        EXPECT_DEATH(user.reclaim(), "more chunks are freed than allocated") << num_between;
    }
}

// Two threads free the same chunk at once: at least one of them sees that it was freed already.
TEST(SegmentPool, DoubleRetireAtOnce) {
    alignas(32) uint64 memory[8]{};
    const SegmentRange range{.memory = memory, .end = 2, .inverse = 1, .size = size_32};
    constexpr uint32 num_rounds = 20000;
    std::atomic<uint32> num_ready{};
    std::atomic<uint32> num_marked{};
    uint32 num_undetected = 0;
    run_threads(2, [&](uint32 index) {
        for (uint32 round = 0; round < num_rounds; round++) {
            if (index == 0) {
                std::atomic_ref{memory[0]}.store(round, std::memory_order_relaxed);
                num_marked = 0;
            }
            num_ready++;
            while (num_ready < 4 * round + 2) {
            }
            num_marked += mark_retired_(range, memory);
            num_ready++;
            while (num_ready < 4 * round + 4) {
            }
            if (index == 0) {
                num_undetected += num_marked == 0;
            }
        }
    });
    EXPECT_EQ(num_undetected, 0u);
}

TEST(SegmentPoolDeathTest, WriteAfterRetire) {
    SegmentPoolUser user{{12, 12, 12}, 1, small};
    std::vector<void*> ptrs;
    for (uint32 i = 0; i < 10; i++) {
        ptrs.push_back(user.allocate(96, 32));
    }
    user.retire(ptrs[0], 96, 32);
    user.retire(ptrs[1], 96, 32);
    user.retire(ptrs[1], 96, 32); // now the list is not trusted
    for (void* link : {(void*)nullptr, ptrs[0], (void*)((uint64)&user | 1)}) {
        store_chunk_link(ptrs[1], link);
        EXPECT_DEATH(user.reclaim(), "retired chunk was written to after its free");
    }
}

TEST(SegmentPoolDeathTest, Misuse) {
    SegmentPoolRoot root;
    SegmentPoolChunk chunk{&root, small};
    SegmentPoolView view = chunk.view();
    SegmentChunkPoolView segment{view.acquire(size_96)};
    EXPECT_DEATH((void)reclaim_slots(view), "resource that is not retired");
    EXPECT_DEATH((void)reclaim_chunks(segment, segment.slot(0)), "resource that is not retired");
    void* ptr = segment.allocate(96);
    EXPECT_DEATH(view.release(segment.segment), "release of a segment that is in use");
    segment.deallocate(ptr, 96, size_96);
    view.release(segment.segment);
    EXPECT_ASSERT(view.release(segment.segment), "the segment is already released");

    // freed by another thread and by the owner thread, whatever slot it belongs to
    segment = {view.acquire(size_96)};
    std::vector<void*> ptrs;
    for (uint32 i = 0; i < conf_retire_slots; i++) {
        ptrs.push_back(segment.allocate(96));
    }
    auto free_twice = [&](void* chunk) {
        (void)retire_chunk(view, chunk, 96, size_96);
        for (void* ptr : ptrs) {
            segment.deallocate(ptr, 96, size_96);
        }
        view.release(segment.segment);
    };
    for (void* chunk : ptrs) {
        EXPECT_ASSERT(free_twice(chunk), "more chunks are freed than allocated");
    }
}

TEST(SegmentPoolDeathTest, UnusedMemoryIsPoisoned) {
    if constexpr (conf_asan_enabled) {
        SegmentPoolRoot root;
        SegmentPoolChunk chunk{&root, small};
        SegmentPoolView view = chunk.view();
        volatile char* memory = chunk.memory;
        EXPECT_DEATH(memory[small_handles] = 1, "use-after-poison");
        EXPECT_DEATH(memory[7 * 4096] = 1, "use-after-poison");
        SegmentChunkPoolView segment{view.acquire(size_96)};
        constexpr uint64 first = small_first_96 * 96;
        EXPECT_DEATH(memory[first] = 1, "use-after-poison");
        const std::vector<void*> ptrs = allocate_for_one_slot(segment, 2, 96);
        void* a = ptrs[0];
        void* b = ptrs[1];
        memory[first] = 1;
        (void)retire_chunk(view, a, 96, size_96);
        (void)retire_chunk(view, b, 96, size_96);
        // the owner reads the links
        EXPECT_EQ(load_chunk_link(b), a);
        EXPECT_DEATH(memory[first + 8] = 1, "use-after-poison");
        EXPECT_DEATH(memory[first + 95] = 1, "use-after-poison");
        RetireSlot* slot = reclaim_slot(view);
        SegmentChunkPool* retired = view.segment_of(slot);
        EXPECT_EQ(reclaim_chunks({retired}, slot), 2u);
        for (uint32 i = 0; i < 2 * conf_retire_slots; i++) {
            void* ptr = retired->range.chunk(small_first_96 + i);
            if (ptr != a && ptr != b) {
                segment.deallocate(ptr, 96, size_96);
            }
        }
        // links of the previous size are poisoned
        view.release(retired);
        segment = {view.acquire(size_1024)};
        EXPECT_DEATH(memory[first] = 1, "use-after-poison");
        constexpr uint64 first_1024 = align(small_handles, 1024);
        EXPECT_EQ(segment.allocate(1024), chunk.memory + first_1024);
        memory[first_1024] = 1;
        memory[first_1024 + 1023] = 1;
        EXPECT_DEATH(memory[first_1024 + 1024] = 1, "use-after-poison");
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
        auto given_back = [&] {
            return segment.segment->free || std::ranges::any_of(segment.segment->slots, [](RetireSlot& slot) { return slot.retired.raw; });
        };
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
                num_reclaimed += user.reclaim();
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
                num_reclaimed += user.reclaim();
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
        EXPECT_EQ(chunk->pool.retired.raw, 0u);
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
                user.reclaim();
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
