#include "cuw4/core/segment_chunk_pool.hpp"

#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#include "common/checks.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/sanitizers.hpp"

using namespace cuw4;

namespace {
    constexpr PoolSize size_96 = PoolSize::create(5, true);
    constexpr PoolSize size_64 = PoolSize::create(6, false);

    // enough to get numbers, there is no memory at the address
    SegmentRange range_of(PoolSize size, uint64 segment_size) {
        return {.memory = (void*)segment_size, .inverse = size.half() ? 0xaaaaaaab : 1, .shift = (uint8)size.shift(), .size = size};
    }

    // One segment with its own memory.
    struct TestSegment {
        TestSegment(PoolSize size, uint64 segment_size, uint32 first = 0, bool with_shadow = false)
            : size{size}, segment_size{segment_size}, first{first}, shadow(with_shadow ? segment_size / conf_min_alignment : 0) {
            memory = (char*)std::aligned_alloc(segment_size, segment_size);
            create();
        }

        TestSegment(const TestSegment&) = delete;

        ~TestSegment() {
            unpoison_memory(memory, segment_size);
            std::free(memory);
        }

        void create() {
            view = SegmentChunkPoolView::create(Memory::from(&handle), {
                .memory = memory,
                .shadow = shadow.empty() ? Memory{} : Memory::from(shadow.data(), alloc_shadow_size(segment_size)),
                .size = size,
                .first = first,
                .end = end(),
            });
        }

        uint32 end() const {
            return (uint32)(segment_size / size.size());
        }

        char* chunk(uint32 number) const {
            return memory + number * size.size();
        }

        PoolSize size;
        uint64 segment_size;
        uint32 first;
        std::vector<AllocRecord> shadow;
        SegmentChunkPool handle;
        char* memory{};
        SegmentChunkPoolView view;
    };
}

// Every address of a segment and all sizes: only the beginning of a chunk has a valid number.
TEST(SegmentRange, NumberOfEveryAddress) {
    constexpr uint64 segment_size = 1 << 18;
    for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
        const PoolSize size{i};
        const SegmentRange range = range_of(size, segment_size);
        const uint32 end = (uint32)(segment_size / size.size());
        for (uint64 offset = 0; offset < segment_size; offset++) {
            const uint32 number = range.number((char*)range.memory + offset);
            if (offset % size.size() == 0) {
                ASSERT_EQ(number, offset / size.size());
            } else {
                ASSERT_GE(number, end) << "size " << size.size() << ", offset " << offset;
            }
        }
    }
}

// the greatest segment, all chunks and addresses around them
TEST(SegmentRange, NumberInTheGreatestSegment) {
    constexpr uint64 segment_size = intpow2(conf_max_chunk_size_log2);
    std::minstd_rand random{42};
    for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
        const PoolSize size{i};
        const SegmentRange range = range_of(size, segment_size);
        const uint32 end = (uint32)(segment_size / size.size());
        const uint32 step = end > 1 << 16 ? 97 : 1;
        for (uint32 expected = 0; expected < end; expected += step) {
            char* chunk = (char*)range.memory + expected * size.size();
            ASSERT_EQ(range.number(chunk), expected);
            for (uint64 offset : {uint64{1}, uint64{32}, size.alignment(), size.size() - 32, 1 + random() % (size.size() - 1)}) {
                if (offset % size.size()) {
                    ASSERT_GE(range.number(chunk + offset), end) << "size " << size.size() << ", offset " << offset;
                }
            }
        }
    }
}

TEST(SegmentChunkPool, Create) {
    TestSegment segment{size_96, 4096, 2};
    ASSERT_TRUE(segment.view);
    EXPECT_EQ(segment.view.memory(), segment.memory);
    EXPECT_TRUE(segment.view.size() == size_96);
    EXPECT_EQ(segment.view.num_used(), 0u);
    EXPECT_TRUE(segment.view.empty());
    EXPECT_FALSE(segment.view.full());
    for (const RetireSlot& slot : segment.handle.slots) {
        EXPECT_EQ(slot.retired.raw, 0u);
        EXPECT_EQ(slot.next_retired, nullptr);
    }
    EXPECT_EQ(segment.handle.list_entry.next, nullptr);
}

TEST(SegmentChunkPool, CreateFailure) {
    alignas(4096) static char memory[4096];
    alignas(SegmentChunkPool) char handle[conf_segment_handle_size + 64];
    AllocRecord records[128];
    const SegmentChunkPoolConfig valid{.memory = memory, .size = size_96, .first = 1, .end = 42};
    auto create = [&](auto&& change) {
        SegmentChunkPoolConfig config = valid;
        change(config);
        bool created = !!SegmentChunkPoolView::create({handle, conf_segment_handle_size}, config);
        unpoison_memory(memory, sizeof(memory));
        return created;
    };
    EXPECT_TRUE(create([](SegmentChunkPoolConfig&) {}));
    EXPECT_FALSE(SegmentChunkPoolView::create({}, valid));
    EXPECT_FALSE(SegmentChunkPoolView::create({handle, 127}, valid));
    EXPECT_FALSE(SegmentChunkPoolView::create({handle + 32, conf_segment_handle_size}, valid));
    EXPECT_FALSE(create([](SegmentChunkPoolConfig& config) { config.memory = nullptr; }));
    EXPECT_FALSE(create([](SegmentChunkPoolConfig& config) { config.memory = memory + 16; }));
    EXPECT_TRUE(create([](SegmentChunkPoolConfig& config) { config.memory = memory + 32; config.end = 41; }));
    EXPECT_FALSE(create([](SegmentChunkPoolConfig& config) { config.size = {}; }));
    EXPECT_FALSE(create([](SegmentChunkPoolConfig& config) { config.size = {PoolSize::num_sizes}; }));
    EXPECT_FALSE(create([](SegmentChunkPoolConfig& config) { config.size = {255}; }));
    EXPECT_FALSE(create([](SegmentChunkPoolConfig& config) { config.first = 42; }));
    EXPECT_FALSE(create([](SegmentChunkPoolConfig& config) { config.end = (1 << 30) / 96 + 1; }));
    EXPECT_FALSE(create([&](SegmentChunkPoolConfig& config) { config.shadow = {records, 42 * 24 - 1}; }));
    EXPECT_TRUE(create([&](SegmentChunkPoolConfig& config) { config.shadow = {records, 42 * 24}; }));
}

TEST(SegmentChunkPool, AllocateUntilFull) {
    for (uint8 i = 0; i < PoolSize::num_sizes; i++) {
        const PoolSize size{i};
        if (size.size() > 1 << 14) {
            continue;
        }
        for (uint32 first : {0, 1, 3}) {
            TestSegment segment{size, 1 << 16, first};
            for (uint32 number = first; number < segment.end(); number++) {
                ASSERT_FALSE(segment.view.full());
                void* ptr = segment.view.allocate(size.size());
                ASSERT_EQ(ptr, segment.chunk(number));
                ASSERT_TRUE(is_aligned(ptr, size.alignment()));
                std::memset(ptr, 1, size.size());
                ASSERT_EQ(segment.view.num_used(), number - first + 1);
            }
            EXPECT_TRUE(segment.view.full());
            EXPECT_EQ(segment.view.allocate(1), nullptr);
            for (uint32 number = first; number < segment.end(); number++) {
                ASSERT_FALSE(segment.view.empty());
                segment.view.deallocate(segment.chunk(number), size.size(), size);
            }
            EXPECT_TRUE(segment.view.empty());
        }
    }
}

// freed chunks go before the ones that were never used, the last one goes first
TEST(SegmentChunkPool, Order) {
    TestSegment segment{size_96, 4096};
    void* a = segment.view.allocate(96);
    void* b = segment.view.allocate(65);
    void* c = segment.view.allocate(1);
    segment.view.deallocate(a, 96, size_96);
    segment.view.deallocate(c, 1, size_96);
    EXPECT_EQ(segment.view.num_used(), 1u);
    EXPECT_EQ(segment.view.allocate(80), c);
    EXPECT_EQ(segment.view.allocate(80), a);
    EXPECT_EQ(segment.view.allocate(80), segment.chunk(3));
    segment.view.deallocate(b, 65, size_96);
    EXPECT_EQ(segment.view.allocate(80), b);
}

TEST(SegmentChunkPool, PutList) {
    TestSegment segment{size_64, 4096};
    void* chunks[5];
    for (void*& chunk : chunks) {
        chunk = segment.view.allocate(64);
        segment.view.end_use(chunk, 64, size_64);
    }
    segment.view.put(chunks[4]);
    store_chunk_link(chunks[0], chunks[1]);
    store_chunk_link(chunks[1], chunks[2]);
    store_chunk_link(chunks[2], chunks[3]); // does not belong to the list, the link of the tail does not matter
    segment.view.put_list(chunks[0], chunks[2], 3);
    EXPECT_EQ(segment.view.num_used(), 1u);
    for (uint32 i : {0, 1, 2, 4}) {
        EXPECT_EQ(segment.view.take(), chunks[i]);
    }
    EXPECT_EQ(segment.view.take(), segment.chunk(5));
}

// A chunk may be kept outside of the segment, which counts it as used then.
TEST(SegmentChunkPool, ChunkInCache) {
    TestSegment segment{size_64, 4096, 0, true};
    void* cached = segment.view.allocate(50);
    segment.view.end_use(cached, 50, size_64);
    EXPECT_EQ(segment.view.num_used(), 1u);
    EXPECT_NE(segment.view.allocate(50), cached);
    EXPECT_DEATH(segment.view.end_use(cached, 50, size_64), "double free");
    segment.view.begin_use(cached, 60);
    segment.view.end_use(cached, 60, size_64);
    segment.view.put(cached);
    EXPECT_EQ(segment.view.num_used(), 1u);
}

TEST(SegmentChunkPool, OnlyLinkIsWritten) {
    TestSegment segment{size_96, 4096};
    auto* ptr = (char*)segment.view.allocate(96);
    std::memset(ptr, 0x5a, 96);
    segment.view.deallocate(ptr, 96, size_96);
    unpoison_memory(ptr, 96);
    for (uint32 i = sizeof(void*); i < 96; i++) {
        ASSERT_EQ(ptr[i], 0x5a) << i;
    }
}

TEST(SegmentChunkPoolDeathTest, InvalidFreeWithoutShadow) {
    TestSegment segment{size_96, 4096, 2};
    auto* ptr = (char*)segment.view.allocate(80);
    (void)segment.view.allocate(80);
    auto free = [&](void* ptr, PoolSize size = size_96) { segment.view.deallocate(ptr, 80, size); };
    const char* no_allocation = "invalid free: there is no allocation of a pool at this address";
    for (uint32 offset : {1, 8, 32, 64, 95}) {
        EXPECT_DEATH(free(ptr + offset), no_allocation) << offset;
    }
    EXPECT_DEATH(free(segment.chunk(0)), no_allocation);
    EXPECT_DEATH(free(segment.chunk(1)), no_allocation);
    EXPECT_DEATH(free(segment.chunk(4)), no_allocation); // was never used
    EXPECT_DEATH(free(segment.chunk(41)), no_allocation);
    EXPECT_DEATH(free(segment.chunk(42)), no_allocation); // the rest of the segment
    for (PoolSize size : {size_64, PoolSize::create(5, false), PoolSize::create(7, false), PoolSize::create(6, true), PoolSize{}}) {
        EXPECT_DEATH(free(ptr, size), "invalid free: memory was allocated with another size or alignment");
    }
    free(ptr);
    free(segment.chunk(3));
    EXPECT_DEATH(free(ptr), "more chunks are freed than allocated");
}

TEST(SegmentChunkPoolDeathTest, InvalidFreeWithShadow) {
    TestSegment segment{size_96, 4096, 2, true};
    auto* ptr = (char*)segment.view.allocate(80);
    void* freed = segment.view.allocate(80);
    segment.view.deallocate(freed, 80, size_96);
    EXPECT_DEATH(segment.view.deallocate(freed, 80, size_96), "double free");
    EXPECT_DEATH(segment.view.deallocate(ptr, 81, size_96), "size mismatch");
    EXPECT_DEATH(segment.view.deallocate(ptr, 96, size_96), "size mismatch");
    EXPECT_DEATH(segment.view.deallocate(ptr + 32, 80, size_96), "no allocation of a pool");
    // a corrupted list gives out a chunk that is in use
    EXPECT_DEATH({
        unpoison_memory(freed, sizeof(void*));
        store_chunk_link(freed, ptr);
        (void)segment.view.allocate(96);
        (void)segment.view.allocate(96);
    }, "memory that is in use is given out again");
}

TEST(SegmentChunkPoolDeathTest, Misuse) {
    TestSegment segment{size_96, 4096};
    EXPECT_ASSERT((void)segment.view.allocate(0), "size does not fit");
    EXPECT_ASSERT((void)segment.view.allocate(97), "size does not fit");
    void* ptr = segment.view.allocate(96);
    EXPECT_DEATH(segment.view.put_list(ptr, ptr, 2), "more chunks are freed than allocated");
}

TEST(SegmentChunkPoolDeathTest, UnusedMemoryIsPoisoned) {
    if constexpr (conf_asan_enabled) {
        TestSegment segment{size_96, 4096};
        volatile char* memory = segment.memory;
        EXPECT_DEATH(memory[0] = 1, "use-after-poison");
        void* ptr = segment.view.allocate(20);
        memory[0] = 1;
        memory[19] = 1;
        EXPECT_DEATH(memory[20] = 1, "use-after-poison");
        EXPECT_DEATH(memory[95] = 1, "use-after-poison");
        segment.view.deallocate(ptr, 20, size_96);
        // only the link is accessible
        EXPECT_EQ(load_chunk_link(ptr), nullptr);
        EXPECT_DEATH(memory[8] = 1, "use-after-poison");
        EXPECT_DEATH(memory[95] = 1, "use-after-poison");

        // less than the link
        EXPECT_EQ(segment.view.allocate(3), ptr);
        memory[2] = 1;
        EXPECT_DEATH(memory[3] = 1, "use-after-poison");
        segment.view.deallocate(ptr, 3, size_96);
        EXPECT_EQ(load_chunk_link(ptr), nullptr);
        EXPECT_EQ(segment.view.allocate(96), ptr);
        std::memset(ptr, 1, 96);
        EXPECT_DEATH(memory[96] = 1, "use-after-poison");
    }
}
