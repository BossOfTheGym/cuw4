#include "cuw4/core/arena_segments.hpp"

#include <cstring>
#include <set>
#include <vector>

#include <gtest/gtest.h>

#include "common/checks.hpp"
#include "common/segment_arenas.hpp"

using namespace cuw4;

TEST(ArenaSegments, InvalidConfig) {
    ArenaRoot root;
    SegmentArenaChunk chunk{&root, 15, 12};
    const ArenaSegmentsConfig valid{.owner = &root, .type = 1, .memory = chunk.memory, .memory_size = 1 << 15, .segment_size_log2 = 12};
    ArenaSegments handle;
    EXPECT_TRUE(ArenaSegmentsView::create(Memory::from(&handle), valid));
    auto expect_invalid = [&](auto&& change) {
        ArenaSegmentsConfig config = valid;
        change(config);
        testing::internal::CaptureStderr();
        EXPECT_FALSE(ArenaSegmentsView::create(Memory::from(&handle), config));
        (void)testing::internal::GetCapturedStderr();
    };
    expect_invalid([](auto& config) { config.owner = nullptr; });
    expect_invalid([](auto& config) { config.type = ChunkHeader::num_types; });
    expect_invalid([](auto& config) { config.memory = nullptr; });
    expect_invalid([](auto& config) { config.memory = advance_ptr(config.memory, 1 << 11); });
    expect_invalid([](auto& config) { config.memory_size = 0; });
    expect_invalid([](auto& config) { config.memory_size += 1 << 11; });
    expect_invalid([](auto& config) { config.segment_size_log2 = min_arena_segment_size_log2 - 1; });
    expect_invalid([](auto& config) { config.segment_size_log2 = 16; });
    expect_invalid([](auto& config) { config.segment_size_log2 = 64; });
    AllocRecord records[2]{};
    expect_invalid([&](auto& config) { config.shadow = Memory::from(&records); });
}

// The handle is at the beginning of the segment, any address of the segment leads to it.
TEST(ArenaSegments, HandleIsFoundByAddress) {
    for (uint64 segment_size_log2 : {9, 12, 15}) {
        ArenaRoot root;
        SegmentArenaChunk chunk{&root, 15, segment_size_log2};
        const uint64 segment_size = intpow2(segment_size_log2);
        ASSERT_EQ(chunk.view().num_segments(), chunk.size / segment_size);
        for (uint64 i = 0; i < chunk.view().num_segments(); i++) {
            FastArena* arena = chunk.view().acquire();
            ASSERT_EQ(arena, advance_ptr(chunk.memory, i * segment_size));
            FastArenaView view{arena};
            EXPECT_EQ(view.header().owner(), &root);
            EXPECT_EQ(view.header().type(), SegmentArenaChunk::type);
            EXPECT_EQ(view.memory(), arena + 1);
            EXPECT_EQ(view.memory_size(), segment_size - sizeof(FastArena));
            // the last byte
            void* whole = view.allocate(view.remaining(), 32);
            std::memset(whole, 1, view.memory_size());
            for (uint64 offset : {uint64{0}, uint64{32}, view.memory_size() - 1}) {
                EXPECT_EQ(chunk.view().arena(advance_ptr(whole, offset)), arena);
                EXPECT_EQ(chunk.view().shared_arena(advance_ptr(whole, offset)), arena);
            }
        }
        EXPECT_TRUE(chunk.view().full());
        EXPECT_EQ(chunk.view().acquire(), nullptr);
    }
}

// This is what max_full_size_of_segment promises.
TEST(ArenaSegments, EmptyArenaServesAnyAllowedRequest) {
    for (uint64 segment_size_log2 : {9, 10, 13}) {
        ArenaRoot root;
        SegmentArenaChunk chunk{&root, 14, segment_size_log2};
        FastArenaView arena{chunk.view().acquire()};
        const uint64 max_size = max_full_size_of_segment(segment_size_log2);
        for (uint64 alignment = 1; alignment <= max_size; alignment *= 2) {
            void* ptr = arena.allocate(max_size, alignment);
            ASSERT_NE(ptr, nullptr) << alignment;
            EXPECT_TRUE(is_aligned(ptr, alignment));
            arena.deallocate(ptr, max_size);
            arena.reset();
        }
    }
}

TEST(ArenaSegments, ReleasedArenasGoFirst) {
    ArenaRoot root;
    SegmentArenaChunk chunk{&root, 15, 12};
    ArenaSegmentsView view = chunk.view();
    EXPECT_TRUE(view.empty());
    std::vector<FastArena*> arenas;
    for (uint i = 0; i < 4; i++) {
        arenas.push_back(view.acquire());
    }
    EXPECT_EQ(view.num_used(), 4u);
    void* ptr = FastArenaView{arenas[2]}.allocate(100, 16);
    FastArenaView{arenas[2]}.deallocate(ptr, 100);
    view.release(arenas[2]);
    view.release(arenas[0]);
    EXPECT_EQ(view.num_used(), 2u);
    EXPECT_FALSE(view.full());
    EXPECT_EQ(view.acquire(), arenas[0]);
    EXPECT_EQ(view.acquire(), arenas[2]);
    EXPECT_EQ(FastArenaView{arenas[2]}.allocate(100, 16), ptr); // it was reset
    EXPECT_EQ(view.acquire(), advance_ptr(chunk.memory, 4 << 12));
    std::set<FastArena*> rest;
    while (FastArena* arena = view.acquire()) {
        rest.insert(arena);
    }
    EXPECT_EQ(rest.size(), 3u);
    EXPECT_TRUE(view.full());
}

// Nothing in the segments is touched before they are used.
TEST(ArenaSegments, SegmentsAreCreatedOnDemand) {
    ArenaRoot root;
    SegmentArenaChunk chunk{&root, 14, 12};
    unpoison_memory(chunk.memory, chunk.size);
    std::memset(chunk.memory, 0x5a, chunk.size);
    chunk.create_segments();
    (void)chunk.view().acquire();
    unpoison_memory(chunk.memory, chunk.size);
    for (uint64 i = 1 << 12; i < chunk.size; i++) {
        ASSERT_EQ(((uint8*)chunk.memory)[i], 0x5a) << i;
    }
}

TEST(ArenaSegmentsDeathTest, InvalidUse) {
    ArenaRoot root;
    SegmentArenaChunk chunk{&root, 14, 12};
    unpoison_memory(chunk.memory, chunk.size);
    std::memset(chunk.memory, 0x5a, chunk.size);
    chunk.create_segments();
    FastArena* arena = chunk.view().acquire();
    void* unused = advance_ptr(chunk.memory, (1 << 12) + 1024);
    EXPECT_DEATH((void)chunk.view().arena(unused), "there is no arena at this address");
    EXPECT_DEATH((void)chunk.view().shared_arena(unused), "there is no arena at this address");
    ASSERT_NE(FastArenaView{arena}.allocate(100, 16), nullptr);
    EXPECT_DEATH(chunk.view().release(arena), "reset of an arena that is in use");
}
