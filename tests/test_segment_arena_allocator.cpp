#include "cuw4/arena/segment_arena_allocator.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <random>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "common/checks.hpp"
#include "common/segment_arenas.hpp"
#include "common/threads.hpp"

using namespace cuw4;

namespace {
    constexpr uint64 segment_size_log2 = 12;
    constexpr uint64 segment_size = 1 << segment_size_log2;
    constexpr uint64 max_size = segment_size / 2;
    constexpr uint64 num_segments = 8;
    // an arena has place for one allocation of this size
    constexpr uint64 whole = max_size;

    // Does what the tla does: gives chunks to the allocator and takes them back. A chunk that was released is used for the next one.
    struct ArenaUser {
        explicit ArenaUser(bool with_shadow = false, uint32 max_chunks = 64) : with_shadow{with_shadow} {
            EXPECT_TRUE(view);
            chunks.reserve(max_chunks); // other threads look for chunks while the owner adds them
        }

        ArenaUser(const ArenaUser&) = delete;

        ~ArenaUser() {
            for (SegmentArenaChunk* chunk : chunks) {
                delete chunk;
            }
        }

        void* allocate(uint64 size, uint64 alignment = 32) {
            if (void* ptr = view.allocate(size, alignment)) {
                return ptr;
            }
            if (unused.empty()) {
                CUW4_CHECK(chunks.size() < chunks.capacity(), "too many chunks");
                chunks.push_back(new SegmentArenaChunk{&root, 15, segment_size_log2, with_shadow});
                unused.push_back(chunks.back());
            }
            SegmentArenaChunk* chunk = unused.back();
            unused.pop_back();
            chunk->create_segments();
            return view.allocate_from(&chunk->segments, size, alignment);
        }

        void deallocate(void* ptr, uint64 size) {
            release(view.deallocate(&find(ptr)->segments, ptr, size));
        }

        // any other thread
        static void retire(SegmentArenaChunk* chunk, void* ptr, uint64 size) {
            ArenaRoot::retire(chunk->view().shared_arena(ptr), ptr, size);
        }

        void retire(void* ptr, uint64 size) {
            retire(find(ptr), ptr, size);
        }

        // returns the number of arenas
        uint64 reclaim() {
            uint64 count = 0;
            RetiredChunks retired = root.reclaim();
            while (ChunkHandle* handle = retired.pop()) {
                release(view.reclaim(&find(handle)->segments, (FastArena*)handle));
                count++;
            }
            return count;
        }

        void release_idle() {
            while (ArenaSegments* chunk = view.take_idle()) {
                release(chunk);
            }
        }

        void release(ArenaSegments* segments) {
            if (!segments) {
                return;
            }
            CUW4_CHECK(ArenaSegmentsView{segments}.empty(), "a chunk that is in use is released");
            auto* chunk = (SegmentArenaChunk*)segments;
            CUW4_CHECK(std::find(unused.begin(), unused.end(), chunk) == unused.end(), "a chunk is released twice");
            unused.push_back(chunk);
        }

        SegmentArenaChunk* find(const void* ptr) const {
            for (SegmentArenaChunk* chunk : chunks) {
                if (chunk->contains(ptr)) {
                    return chunk;
                }
            }
            CUW4_ABORT("pointer does not belong to any chunk");
        }

        uint64 num_chunks() const {
            return chunks.size() - unused.size();
        }

        FastArena* arena(const void* ptr) const {
            return find(ptr)->view().arena(ptr);
        }

        // Every chunk is where it has to be: in the list exactly if it has a free arena, and at most one of them is empty.
        void check() {
            uint64 num_listed = 0;
            uint64 num_empty = 0;
            for (ListEntry* entry = list_head(&arenas.chunks); entry; entry = list_next(&arenas.chunks, entry)) {
                ArenaSegmentsView chunk{cuw4_field_to_obj(entry, ArenaSegments, list_entry)};
                ASSERT_FALSE(chunk.full());
                num_listed++;
                num_empty += chunk.empty();
                ASSERT_TRUE(!chunk.empty() || chunk.segments == arenas.idle);
            }
            uint64 num_free = 0;
            for (SegmentArenaChunk* chunk : chunks) {
                const bool in_use = std::find(unused.begin(), unused.end(), chunk) == unused.end();
                num_free += in_use && !chunk->view().full();
            }
            ASSERT_EQ(num_listed, num_free);
            ASSERT_LE(num_empty, 1u);
        }

        SegmentArenaAllocator arenas;
        SegmentArenaAllocatorView view = SegmentArenaAllocatorView::create(Memory::from(&arenas));
        ArenaRoot root;
        bool with_shadow;
        std::vector<SegmentArenaChunk*> chunks;
        std::vector<SegmentArenaChunk*> unused;
    };

    // the parameter tells who frees: the owner or another thread
    struct SegmentArenas : testing::TestWithParam<bool> {
        static void deallocate(ArenaUser& user, void* ptr, uint64 size) {
            if (GetParam()) {
                user.retire(ptr, size);
                user.reclaim();
            } else {
                user.deallocate(ptr, size);
            }
        }
    };
}

INSTANTIATE_TEST_SUITE_P(Remote, SegmentArenas, testing::Bool());

TEST_P(SegmentArenas, CurrentArenaIsResetInPlace) {
    ArenaUser user;
    void* first = user.allocate(100);
    void* second = user.allocate(200);
    EXPECT_EQ(subptr(second, first), 128);
    deallocate(user, first, 100);
    // something is in use, memory of a single allocation is not reused
    void* third = user.allocate(100);
    EXPECT_NE(third, first);
    deallocate(user, second, 200);
    deallocate(user, third, 100);
    for (uint i = 0; i < 1000; i++) {
        ASSERT_EQ(user.allocate(500), first);
        deallocate(user, first, 500);
    }
    EXPECT_EQ(user.num_chunks(), 1u);
}

// A full arena is left at once and comes back only when it is empty.
TEST_P(SegmentArenas, FullArenaWaitsUntilItIsEmpty) {
    ArenaUser user;
    void* small[2] = {user.allocate(1000), user.allocate(1000)};
    FastArena* first = user.arena(small[0]);
    void* big = user.allocate(max_size);
    EXPECT_NE(user.arena(big), first);
    // the first one still has place for this, nobody looks there
    EXPECT_GT(FastArenaView{first}.remaining(), 100u);
    void* next = user.allocate(100);
    EXPECT_EQ(user.arena(next), user.arena(big));

    deallocate(user, small[0], 1000);
    void* other = user.allocate(max_size);
    EXPECT_NE(user.arena(other), first);
    deallocate(user, small[1], 1000);
    // free arenas go before those that were never used
    EXPECT_EQ(user.arena(user.allocate(max_size)), first);
    user.check();
}

TEST_P(SegmentArenas, LastFreeArenaGoesFirst) {
    ArenaUser user;
    std::vector<void*> ptrs;
    for (uint64 i = 0; i < 3 * num_segments; i++) {
        ptrs.push_back(user.allocate(whole));
    }
    EXPECT_EQ(user.num_chunks(), 3u);
    for (uint i : {1, 10, 20, 11}) {
        deallocate(user, ptrs[i], whole);
        user.check();
    }
    // the chunk of the last one first
    for (uint i : {11, 10, 20, 1}) {
        EXPECT_EQ(user.allocate(whole), ptrs[i]);
        user.check();
    }
    EXPECT_EQ(user.num_chunks(), 3u);
}

// One empty chunk is kept, so nothing is taken and returned at the border.
TEST_P(SegmentArenas, OneEmptyChunkIsKept) {
    ArenaUser user;
    std::vector<void*> ptrs;
    for (uint64 i = 0; i < 4 * num_segments; i++) {
        ptrs.push_back(user.allocate(whole));
    }
    ASSERT_EQ(user.num_chunks(), 4u);
    // the current arena is in the last chunk
    for (uint64 i = 0; i < num_segments; i++) {
        deallocate(user, ptrs[i], whole);
    }
    EXPECT_EQ(user.num_chunks(), 4u);
    for (uint64 i = num_segments; i < 3 * num_segments; i++) {
        deallocate(user, ptrs[i], whole);
        user.check();
    }
    EXPECT_EQ(user.num_chunks(), 2u);
    void* ptr = user.allocate(whole);
    EXPECT_EQ(user.find(ptr), user.find(ptrs[0]));
    deallocate(user, ptr, whole);
    for (uint64 i = 3 * num_segments; i < 4 * num_segments; i++) {
        deallocate(user, ptrs[i], whole);
        user.check();
    }
    user.release_idle();
    EXPECT_EQ(user.num_chunks(), 0u);
    EXPECT_EQ(user.view.take_idle(), nullptr);
    EXPECT_NE(user.allocate(100), nullptr);
}

TEST_P(SegmentArenas, IdleChunkIsNotTakenIfItIsUsed) {
    ArenaUser user;
    std::vector<void*> ptrs;
    for (uint64 i = 0; i < 2 * num_segments; i++) {
        ptrs.push_back(user.allocate(whole));
    }
    for (uint64 i = 0; i < num_segments; i++) {
        deallocate(user, ptrs[i], whole);
    }
    void* ptr = user.allocate(whole); // from the chunk that was empty
    EXPECT_EQ(user.view.take_idle(), nullptr);
    EXPECT_EQ(user.num_chunks(), 2u);
    deallocate(user, ptr, whole);
    user.release_idle();
    EXPECT_EQ(user.num_chunks(), 1u);
}

TEST(SegmentArenaAllocator, CurrentArenaStaysIfThereIsNoOther) {
    ArenaUser user;
    std::vector<void*> ptrs;
    for (uint64 i = 0; i < num_segments; i++) {
        ptrs.push_back(user.allocate(max_size));
    }
    // there is no other arena, and this one still has place for something small
    EXPECT_EQ(user.view.allocate(max_size, 32), nullptr);
    void* small = user.view.allocate(100, 32);
    ASSERT_NE(small, nullptr);
    EXPECT_EQ(user.arena(small), user.arena(ptrs.back()));
}

TEST(SegmentArenaAllocator, EveryArenaIsRetiredByItself) {
    ArenaUser user;
    std::vector<void*> ptrs;
    for (uint64 i = 0; i < num_segments; i++) {
        ptrs.push_back(user.allocate(1000));
        ptrs.push_back(user.allocate(1000));
        ptrs.push_back(user.allocate(1000));
    }
    for (void* ptr : ptrs) {
        user.retire(ptr, 1000);
    }
    EXPECT_EQ(user.num_chunks(), 1u);
    EXPECT_EQ(user.reclaim(), num_segments);
    EXPECT_EQ(user.reclaim(), 0u);
    user.check();
    user.release_idle();
    EXPECT_EQ(user.num_chunks(), 0u);
}

TEST(SegmentArenaAllocatorDeathTest, DoubleFree) {
    ArenaUser user{true};
    void* ptr = user.allocate(100);
    void* other = user.allocate(100);
    user.deallocate(ptr, 100);
    EXPECT_DEATH(user.deallocate(ptr, 100), "double free");
    EXPECT_DEATH(user.retire(ptr, 100), "double free");
    EXPECT_DEATH(user.deallocate(other, 90), "size mismatch");
    EXPECT_DEATH(user.deallocate(advance_ptr(other, 32), 32), "there is no allocation at this address");
}

namespace {
    struct Object {
        uint8* ptr{};
        uint64 size{};
        uint8 pattern{};
    };

    bool intact(const Object& object) {
        return std::all_of(object.ptr, object.ptr + object.size, [&](uint8 value) { return value == object.pattern; });
    }
}

// Random sizes, alignments and deaths. The model knows how much is used in every arena.
TEST(SegmentArenaAllocator, RandomOperations) {
    for (bool with_shadow : {false, true}) {
        ArenaUser user{with_shadow, 1000};
        std::minstd_rand random{42};
        std::vector<Object> live;
        for (uint i = 0; i < 40000; i++) {
            const bool growing = i / 4000 % 2 == 0;
            if (live.empty() || random() % 8 < (growing ? 5 : 3)) {
                const uint64 alignment = uint64{1} << (random() % 4 ? 0 : random() % segment_size_log2);
                const uint64 size = 1 + random() % (uint64{1} << (random() % segment_size_log2));
                Object object{(uint8*)user.allocate(size, alignment), size, (uint8)random()};
                ASSERT_NE(object.ptr, nullptr);
                ASSERT_TRUE(is_aligned(object.ptr, alignment));
                ASSERT_LE((uint64)object.ptr % segment_size + size, segment_size);
                std::memset(object.ptr, object.pattern, size);
                live.push_back(object);
            } else {
                std::swap(live[random() % live.size()], live.back());
                Object object = live.back();
                live.pop_back();
                ASSERT_TRUE(intact(object)) << "memory is corrupted";
                if (random() % 3) {
                    user.deallocate(object.ptr, object.size);
                } else {
                    user.retire(object.ptr, object.size);
                }
            }
            if (random() % 50 == 0) {
                user.reclaim();
            }
            if (i % 500 == 0) {
                ASSERT_NO_FATAL_FAILURE(user.check());
            }
            if (i % 5000 == 0) {
                // an arena is in use exactly if there is a live object in it, or if it is the current one
                user.reclaim();
                std::vector<FastArena*> used{user.arenas.current};
                for (const Object& object : live) {
                    used.push_back(user.arena(object.ptr));
                }
                std::sort(used.begin(), used.end());
                used.erase(std::unique(used.begin(), used.end()), used.end());
                uint64 num_used = 0;
                for (SegmentArenaChunk* chunk : user.chunks) {
                    const bool in_use = std::find(user.unused.begin(), user.unused.end(), chunk) == user.unused.end();
                    num_used += in_use ? chunk->view().num_used() : 0;
                }
                ASSERT_EQ(num_used, used.size());
            }
        }
        for (const Object& object : live) {
            ASSERT_TRUE(intact(object)) << "memory is corrupted";
            user.deallocate(object.ptr, object.size);
        }
        user.reclaim();
        user.release_idle();
        EXPECT_EQ(user.num_chunks(), 0u);
    }
}

// The owner allocates, all threads replace objects in a common table, so most of them die in a wrong thread.
TEST(SegmentArenaAllocator, RetiredByOtherThreads) {
    struct Slot {
        std::atomic<uint8*> ptr{};
    };
    constexpr uint64 num_slots = 256;
    constexpr uint64 size = 200;
    ArenaUser user{true, 4000};
    // threads look for the chunk by the address, so all chunks exist from the beginning
    std::vector<void*> ptrs;
    for (uint64 i = 0; i < 100 * num_segments; i++) {
        ptrs.push_back(user.allocate(whole));
    }
    for (void* ptr : ptrs) {
        user.deallocate(ptr, whole);
    }
    const uint64 num_chunks = user.chunks.size();
    std::vector<Slot> slots(num_slots);
    std::atomic<bool> stop{false};
    run_threads(4, [&](uint thread) {
        std::minstd_rand random{thread + 1};
        if (thread == 0) {
            for (uint i = 0; i < 100000; i++) {
                if (i % 64 == 0) {
                    user.reclaim();
                }
                auto* ptr = (uint8*)user.allocate(size);
                std::memset(ptr, (int)(uintptr)ptr >> 5, size);
                uint8* old = slots[random() % num_slots].ptr.exchange(ptr, std::memory_order_acq_rel);
                if (old) {
                    user.deallocate(old, size);
                }
            }
            stop.store(true, std::memory_order_relaxed);
            return;
        }
        while (!stop.load(std::memory_order_relaxed)) {
            if (uint8* ptr = slots[random() % num_slots].ptr.exchange(nullptr, std::memory_order_acq_rel)) {
                CUW4_CHECK(intact({ptr, size, (uint8)((int)(uintptr)ptr >> 5)}), "memory is corrupted");
                user.retire(ptr, size);
            }
        }
    });
    ASSERT_EQ(user.chunks.size(), num_chunks) << "the test needs more chunks";
    for (Slot& slot : slots) {
        if (uint8* ptr = slot.ptr.load()) {
            user.deallocate(ptr, size);
        }
    }
    user.reclaim();
    user.check();
    user.release_idle();
    EXPECT_EQ(user.num_chunks(), 0u);
}
