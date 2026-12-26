#include "cuw4/core/fast_arena.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#include <sys/mman.h>

#include "common/checks.hpp"
#include "common/single_step.hpp"
#include "common/threads.hpp"
#include "cuw4/base/backoff.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/sanitizers.hpp"

using namespace cuw4;

namespace {
    constexpr uint64 max_alignment = 4096;

    struct alignas(conf_owner_alignment) Owner {
        RetireReclaimPtr root = RetireReclaimPtr::from_ptr(nullptr, true);
    };

    // Arena with its own memory. Offset shifts the memory from a boundary of the maximum alignment.
    struct TestArena {
        explicit TestArena(uint64 size, bool with_shadow = false, uint64 offset = 0, Owner* arena_owner = nullptr)
            : size{size}, shadow(with_shadow ? size / conf_min_alignment : 0) {
            allocated = (char*)std::aligned_alloc(max_alignment, align(size + offset, max_alignment));
            memory = allocated + offset;
            create(arena_owner ? arena_owner : &owner);
        }

        // also starts over, as if the chunk was released and allocated again
        void create(Owner* arena_owner) {
            view = FastArenaView::create(Memory::from(&handle), {
                .owner = arena_owner,
                .type = 5,
                .memory = memory,
                .memory_size = size,
                .shadow = shadow_memory(),
            });
        }

        TestArena(const TestArena&) = delete;

        ~TestArena() {
            unpoison_memory(memory, size);
            std::free(allocated);
        }

        Memory shadow_memory() {
            return shadow.empty() ? Memory{} : Memory::from(shadow.data(), alloc_shadow_size(size));
        }

        uint64 offset_of(const void* ptr) const {
            return (uint64)subptr(ptr, memory);
        }

        uint64 size;
        std::vector<AllocRecord> shadow;
        Owner owner;
        FastArena handle;
        char* allocated{};
        char* memory{};
        FastArenaView view;
    };

    struct Allocation {
        char* ptr;
        uint64 size;
        char value;

        void fill() const {
            std::memset(ptr, value, size);
        }

        bool intact() const {
            return std::all_of(ptr, ptr + size, [this](char byte) { return byte == value; });
        }
    };
}

TEST(FastArena, Create) {
    TestArena arena{1024};
    ASSERT_TRUE(arena.view);
    EXPECT_EQ(arena.view.header().owner(), &arena.owner);
    EXPECT_EQ(arena.view.header().type(), 5u);
    EXPECT_EQ(((ChunkHeader*)&arena.handle)->owner(), &arena.owner);
    EXPECT_EQ(arena.view.memory(), arena.memory);
    EXPECT_EQ(arena.view.memory_size(), 1024u);
    EXPECT_EQ(arena.view.remaining(), 1024u);
    EXPECT_TRUE(arena.view.empty());
    EXPECT_TRUE(arena.view.resettable());
    EXPECT_FALSE(arena.handle.retired.retired());
    EXPECT_EQ(arena.handle.next_retired, nullptr);
    EXPECT_EQ(arena.handle.list_entry.next, nullptr);
}

TEST(FastArena, CreateFailure) {
    alignas(64) char memory[256];
    alignas(conf_cacheline) char handle[conf_handle_size];
    Owner owner;
    AllocRecord records[8];
    const FastArenaConfig valid{.owner = &owner, .type = 63, .memory = memory, .memory_size = 256};
    auto create = [&](auto&& change) {
        FastArenaConfig config = valid;
        change(config);
        bool created = !!FastArenaView::create({handle, conf_handle_size}, config);
        unpoison_memory(memory, sizeof(memory));
        return created;
    };
    EXPECT_TRUE(create([](FastArenaConfig&) {}));
    EXPECT_FALSE(FastArenaView::create({}, valid));
    EXPECT_FALSE(FastArenaView::create({handle, conf_handle_size - 1}, valid));
    EXPECT_FALSE(FastArenaView::create({handle + 32, conf_handle_size}, valid));
    EXPECT_FALSE(create([](FastArenaConfig& config) { config.owner = nullptr; }));
    EXPECT_FALSE(create([&](FastArenaConfig& config) { config.owner = (char*)&owner + 32; }));
    EXPECT_FALSE(create([](FastArenaConfig& config) { config.type = 64; }));
    EXPECT_FALSE(create([](FastArenaConfig& config) { config.memory = nullptr; }));
    EXPECT_FALSE(create([&](FastArenaConfig& config) { config.memory = memory + 16; }));
    EXPECT_FALSE(create([](FastArenaConfig& config) { config.memory_size = 0; }));
    EXPECT_FALSE(create([](FastArenaConfig& config) { config.memory_size = 240; }));
    EXPECT_FALSE(create([](FastArenaConfig& config) { config.memory_size = (uint64{1} << conf_max_chunk_size_log2) + 32; }));
    EXPECT_FALSE(create([&](FastArenaConfig& config) { config.shadow = {records, 63}; }));
    EXPECT_TRUE(create([&](FastArenaConfig& config) { config.shadow = {records, 64}; }));
}

TEST(FastArena, AllocateUntilExhausted) {
    TestArena arena{256};
    EXPECT_EQ(arena.view.allocate(1, 16), arena.memory);
    EXPECT_EQ(arena.view.allocate(33, 16), arena.memory + 32);
    EXPECT_EQ(arena.view.remaining(), 160u);
    EXPECT_FALSE(arena.view.empty());
    EXPECT_FALSE(arena.view.resettable());

    EXPECT_FALSE(arena.view.can_allocate(161, 16));
    EXPECT_EQ(arena.view.allocate(161, 16), nullptr);
    EXPECT_TRUE(arena.view.can_allocate(160, 16));
    EXPECT_EQ(arena.view.allocate(160, 16), arena.memory + 96);
    EXPECT_EQ(arena.view.remaining(), 0u);
    EXPECT_FALSE(arena.view.can_allocate(1, 16));
    EXPECT_EQ(arena.view.allocate(1, 16), nullptr);
}

TEST(FastArena, HugeRequestsDoNotOverflow) {
    TestArena arena{256};
    (void)arena.view.allocate(16, 16);
    for (uint64 size : {~uint64{}, ~uint64{} - 31, ~uint64{} - 32, uint64{1} << 63}) {
        EXPECT_FALSE(arena.view.can_allocate(size, 16));
        EXPECT_EQ(arena.view.allocate(size, 16), nullptr);
        EXPECT_EQ(arena.view.allocate(size, 64), nullptr);
    }
    EXPECT_EQ(arena.view.allocate(16, uint64{1} << 63), nullptr);
    EXPECT_EQ(arena.view.remaining(), 224u);
}

TEST(FastArena, AlignmentPaddingIsFreed) {
    TestArena arena{8192};
    void* first = arena.view.allocate(16, 4096);
    EXPECT_EQ(first, arena.memory);
    void* second = arena.view.allocate(100, 1024);
    EXPECT_EQ(second, arena.memory + 1024);
    EXPECT_EQ(arena.handle.freed, 1024u - 32);
    EXPECT_EQ(arena.handle.top, 1024u + 128);

    // fits without the padding only
    EXPECT_FALSE(arena.view.can_allocate(4097, 4096));
    EXPECT_EQ(arena.view.allocate(4097, 4096), nullptr);
    EXPECT_EQ(arena.handle.top, 1024u + 128);
    EXPECT_EQ(arena.view.allocate(4096, 4096), arena.memory + 4096);
    EXPECT_EQ(arena.view.remaining(), 0u);

    arena.view.deallocate(first, 16);
    arena.view.deallocate(second, 100);
    EXPECT_FALSE(arena.view.resettable());
    arena.view.deallocate(arena.memory + 4096, 4096);
    EXPECT_TRUE(arena.view.resettable());
}

// the address is aligned, not the offset
TEST(FastArena, MemoryIsLessAlignedThanAllocation) {
    TestArena arena{4096, false, 96};
    EXPECT_EQ(arena.view.allocate(16, 16), arena.memory);
    EXPECT_EQ(arena.view.allocate(16, 64), arena.memory + 32);
    EXPECT_EQ(arena.view.allocate(16, 2048), arena.memory + 1952);
    EXPECT_EQ(arena.view.allocate(16, 4096), arena.memory + 4000);
}

// A batch in the middle of an arena, pieces are freed in any order by both ways.
TEST(FastArena, Divide) {
    std::minstd_rand random{42};
    for (bool with_shadow : {false, true}) {
        for (uint64 size : {1, 32, 33, 100, 256}) {
            for (uint64 stride : {32, 64, 128, 256}) {
                for (uint64 count : {1, 2, 7}) {
                    if (stride < size) {
                        continue;
                    }
                    TestArena arena{4096, with_shadow};
                    void* first = arena.view.allocate(32, 32);
                    const BatchLayout batch{count, size, stride};
                    const uint64 rounded_size = align(size, 32);
                    auto* ptr = (char*)arena.view.allocate(batch.total_size(), 256);
                    ASSERT_NE(ptr, nullptr);
                    arena.view.divide(ptr, batch);
                    // only the gaps and the padding are freed, there is no gap at the end
                    EXPECT_EQ(arena.view.remaining(), 4096 - 256 - (count - 1) * stride - rounded_size);
                    EXPECT_EQ(arena.handle.top - arena.handle.freed, 32 + count * rounded_size);

                    std::vector<Allocation> pieces;
                    for (uint64 i = 0; i < count; i++) {
                        pieces.push_back({ptr + i * stride, size, (char)(i + 1)});
                        pieces.back().fill();
                    }
                    std::shuffle(pieces.begin(), pieces.end(), random);
                    uint64 num_retired = 0;
                    for (const Allocation& piece : pieces) {
                        ASSERT_TRUE(piece.intact());
                        ASSERT_FALSE(arena.view.resettable());
                        if (random() % 2) {
                            (void)arena.view.retire(piece.ptr, size);
                            num_retired++;
                        } else {
                            arena.view.deallocate(piece.ptr, size);
                        }
                    }
                    if (num_retired) {
                        arena.view.reclaim();
                    }
                    EXPECT_FALSE(arena.view.resettable());
                    arena.view.deallocate(first, 32);
                    EXPECT_TRUE(arena.view.resettable());
                }
            }
        }
    }
}

TEST(FastArena, Reset) {
    TestArena arena{256, true};
    for (uint round = 0; round < 3; round++) {
        EXPECT_TRUE(arena.view.empty());
        void* a = arena.view.allocate(100, 16);
        void* b = arena.view.allocate(20, 128);
        EXPECT_EQ(a, arena.memory);
        arena.view.deallocate(b, 20);
        EXPECT_FALSE(arena.view.resettable());
        arena.view.deallocate(a, 100);
        EXPECT_TRUE(arena.view.resettable());
        EXPECT_FALSE(arena.view.empty());
        arena.view.reset();
        EXPECT_EQ(arena.view.remaining(), 256u);
    }
}

TEST(FastArena, RetireAndReclaim) {
    TestArena arena{1024, true};
    void* a = arena.view.allocate(100, 16);
    void* b = arena.view.allocate(16, 256);
    void* c = arena.view.allocate(1, 16);

    EXPECT_FALSE(arena.view.retire(a, 100).retired());
    auto previous = arena.view.retire(c, 1);
    EXPECT_TRUE(previous.retired());
    EXPECT_EQ(previous.data(), 128u);
    EXPECT_FALSE(arena.view.resettable());

    arena.view.reclaim();
    EXPECT_FALSE(arena.handle.retired.retired());
    EXPECT_FALSE(arena.view.resettable());
    EXPECT_FALSE(arena.view.retire(b, 16).retired());
    arena.view.reclaim();
    EXPECT_TRUE(arena.view.resettable());
    arena.view.reset();
    EXPECT_EQ(arena.view.allocate(1024, 16), arena.memory);
}

TEST(FastArena, RetiredChunks) {
    TestArena a{64}, b{64};
    RetireReclaimPtr word;
    RetireReclaimView root{&word};
    (void)root.retire_ptr(&a.handle, SimpleBackoff{}, ChunkRetireOps{});
    (void)root.retire_ptr(&b.handle, SimpleBackoff{}, ChunkRetireOps{});

    RetiredChunks arenas{root.reclaim().ptr<ChunkHandle>()};
    EXPECT_EQ(arenas.pop(), &b.handle.chunk);
    EXPECT_EQ(b.handle.next_retired, nullptr);
    EXPECT_EQ(arenas.pop(), &a.handle.chunk);
    EXPECT_EQ(arenas.pop(), nullptr);
}

TEST(FastArena, RandomOperations) {
    std::minstd_rand random{42};
    for (bool with_shadow : {false, true}) {
        for (uint64 offset : {0, 32, 1056}) {
            TestArena arena{1 << 16, with_shadow, offset};
            std::vector<Allocation> allocations;
            uint64 top = 0, freed = 0;
            for (uint i = 0; i < 20000; i++) {
                if (random() % 100 < 52) {
                    uint64 size = 1 + random() % (random() % 8 ? 256 : 8192);
                    uint64 alignment = uint64{16} << random() % 9;
                    uint64 start = align((uint64)arena.memory + top, alignment) - (uint64)arena.memory;
                    bool fits = start + size <= arena.size;
                    ASSERT_EQ(arena.view.can_allocate(size, alignment), fits);
                    auto* ptr = (char*)arena.view.allocate(size, alignment);
                    ASSERT_EQ(ptr, fits ? arena.memory + start : nullptr);
                    if (fits) {
                        freed += start - top;
                        top = start + align(size, conf_min_alignment);
                        allocations.push_back({ptr, size, (char)random()});
                        allocations.back().fill();
                    }
                } else if (!allocations.empty()) {
                    std::swap(allocations[random() % allocations.size()], allocations.back());
                    Allocation allocation = allocations.back();
                    allocations.pop_back();
                    ASSERT_TRUE(allocation.intact());
                    freed += align(allocation.size, conf_min_alignment);
                    if (random() % 2) {
                        arena.view.deallocate(allocation.ptr, allocation.size);
                    } else {
                        ASSERT_FALSE(arena.view.retire(allocation.ptr, allocation.size).retired());
                        arena.view.reclaim();
                    }
                }
                ASSERT_EQ(arena.handle.top, top);
                ASSERT_EQ(arena.handle.freed, freed);
                ASSERT_EQ(arena.view.resettable(), allocations.empty());
                if (arena.view.resettable()) {
                    arena.view.reset();
                    top = freed = 0;
                }
                if (arena.view.remaining() < 1024) { // start over sooner than random frees do it
                    for (Allocation& allocation : allocations) {
                        ASSERT_TRUE(allocation.intact());
                        arena.view.deallocate(allocation.ptr, allocation.size);
                    }
                    allocations.clear();
                    arena.view.reset();
                    top = freed = 0;
                }
            }
        }
    }
}

TEST(FastArenaDeathTest, InvalidFreeWithoutShadow) {
    TestArena arena{1024};
    auto* ptr = (char*)arena.view.allocate(64, 16);
    (void)arena.view.allocate(64, 16);
    // the address and the range are verified by both ways to free
    for (bool retire : {false, true}) {
        auto free = [&](void* ptr, uint64 size) {
            retire ? (void)arena.view.retire(ptr, size) : arena.view.deallocate(ptr, size);
        };
        EXPECT_DEATH(free(ptr - 32, 16), "not allocated from the arena");
        EXPECT_DEATH(free(ptr + 1024, 16), "not allocated from the arena");
        EXPECT_DEATH(free(ptr, 1025), "not allocated from the arena");
        EXPECT_DEATH(free(ptr, ~uint64{}), "not allocated from the arena");
        EXPECT_DEATH(free(ptr + 16, 16), "pointer is not aligned");
        EXPECT_ASSERT(free(ptr, 0), "size is zero");
    }
    // only the owner knows what is not allocated yet
    EXPECT_DEATH(arena.view.deallocate(ptr + 128, 16), "not allocated from the arena");
    EXPECT_DEATH(arena.view.deallocate(ptr, 129), "not allocated from the arena");
}

TEST(FastArenaDeathTest, FreedMoreThanAllocated) {
    TestArena arena{1024};
    void* ptr = arena.view.allocate(64, 16);
    (void)arena.view.allocate(16, 16);
    arena.view.deallocate(ptr, 64);
    EXPECT_DEATH(arena.view.deallocate(ptr, 64), "more memory is freed than allocated");
    EXPECT_DEATH({
        (void)arena.view.retire(ptr, 64);
        arena.view.reclaim();
    }, "more memory is freed than allocated");
}

TEST(FastArenaDeathTest, InvalidFreeWithShadow) {
    TestArena arena{1024, true};
    auto* ptr = (char*)arena.view.allocate(100, 16);
    auto* aligned = (char*)arena.view.allocate(16, 256);
    auto* freed = (char*)arena.view.allocate(16, 16);
    arena.view.deallocate(freed, 16);
    for (bool retire : {false, true}) {
        auto free = [&](void* ptr, uint64 size) {
            retire ? (void)arena.view.retire(ptr, size) : arena.view.deallocate(ptr, size);
        };
        EXPECT_DEATH(free(ptr + 32, 16), "invalid free: there is no allocation");
        EXPECT_DEATH(free(aligned - 32, 16), "invalid free: there is no allocation"); // padding
        // the rounded size is the same
        EXPECT_DEATH(free(ptr, 101), "size mismatch");
        EXPECT_DEATH(free(freed, 16), "double free");
    }
    // only the shadow knows what is not allocated yet if the thread is not the owner
    EXPECT_DEATH((void)arena.view.retire(freed + 32, 16), "invalid free: there is no allocation");
}

TEST(FastArenaDeathTest, InvalidFreeOfPiece) {
    TestArena arena{4096, true};
    // there are old records under the batch
    while (void* ptr = arena.view.allocate(32, 32)) {
        arena.view.deallocate(ptr, 32);
    }
    arena.view.reset();
    const BatchLayout batch{8, 100, 256};
    auto* ptr = (char*)arena.view.allocate(batch.total_size(), 256);
    arena.view.divide(ptr, batch);
    char* piece = ptr + 3 * 256;
    char* freed = ptr + 5 * 256;
    arena.view.deallocate(freed, 100);
    for (bool retire : {false, true}) {
        auto free = [&](void* ptr, uint64 size) {
            retire ? (void)arena.view.retire(ptr, size) : arena.view.deallocate(ptr, size);
        };
        EXPECT_DEATH(free(piece, 101), "size mismatch");
        EXPECT_DEATH(free(piece, 256), "size mismatch");
        EXPECT_DEATH(free(piece + 32, 68), "double free"); // of the old allocation
        EXPECT_DEATH(free(piece + 128, 100), "double free"); // gap
        EXPECT_DEATH(free(piece + 16, 84), "pointer is not aligned");
        EXPECT_DEATH(free(freed, 100), "double free");
        // pieces cannot be freed together
        EXPECT_DEATH(free(ptr, batch.total_size()), "size mismatch");
        EXPECT_DEATH(free(piece, 256 + 100), "size mismatch");
    }
    // the wrong allocation is divided
    void* next = arena.view.allocate(100, 32);
    EXPECT_DEATH(arena.view.divide(next, batch), "size mismatch");
}

// The table is not reset: records of previous rounds and of previous arenas in the same memory are never taken for live allocations.
TEST(FastArenaDeathTest, OldRecords) {
    TestArena arena{1024, true};
    auto allocate_and_free = [&](uint64 size) {
        std::vector<void*> ptrs;
        while (void* ptr = arena.view.allocate(size, 16)) {
            ptrs.push_back(ptr);
        }
        for (void* ptr : ptrs) {
            arena.view.deallocate(ptr, size);
        }
        arena.view.reset();
    };
    allocate_and_free(32);
    allocate_and_free(100);
    arena.create(&arena.owner);
    allocate_and_free(200);

    auto* ptr = (char*)arena.view.allocate(1024, 16);
    for (uint64 offset = 32; offset < arena.size; offset += 32) {
        AllocRecord record = arena.shadow[offset / 32];
        ASSERT_EQ(record.state, AllocState::Freed) << offset;
    }
    EXPECT_DEATH(arena.view.deallocate(ptr + 32, 32), "double free");
    EXPECT_DEATH((void)arena.view.retire(ptr + 128, 100), "double free");
    EXPECT_DEATH(arena.view.deallocate(ptr, 200), "size mismatch");
    arena.view.deallocate(ptr, 1024);
    EXPECT_TRUE(arena.view.resettable());
}

// The record must be changed before the memory is given back: right after that another thread may allocate the memory or release it
// together with the table. The process that frees is stopped after every instruction.
TEST(FastArena, ShadowIsUpdatedBeforeMemoryIsGivenBack) {
    if (!can_trace_children()) {
        GTEST_SKIP() << "the system does not permit to trace a child";
    }
    struct alignas(conf_cacheline) Shared {
        FastArena handle;
        AllocRecord records[2];
        alignas(conf_min_alignment) char memory[64];
    };
    auto* shared = (Shared*)mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    ASSERT_NE(shared, MAP_FAILED);
    Owner owner;
    for (bool retire : {false, true}) {
        FastArenaView arena = FastArenaView::create(Memory::from(&shared->handle), {
            .owner = &owner,
            .type = 0,
            .memory = shared->memory,
            .memory_size = sizeof(shared->memory),
            .shadow = Memory::from(shared->records, sizeof(shared->records)),
        });
        void* ptr = arena.allocate(40, 16);
        ASSERT_NE(ptr, nullptr);
        auto free = [&] {
            retire ? (void)arena.retire(ptr, 40) : arena.deallocate(ptr, 40);
            return true;
        };
        uint64 num_steps = 0;
        uint64 num_steps_between = 0;
        uint64 num_violations = 0;
        StepResult result = run_steps(free, ~uint64{}, num_steps, [&] {
            bool recorded = shared->records[0].state == AllocState::Freed;
            bool given_back = arena.arena->freed || arena.arena->retired.raw;
            num_steps_between += recorded && !given_back;
            num_violations += given_back && !recorded;
        });
        EXPECT_EQ(result, StepResult::Finished);
        EXPECT_GT(num_steps_between, 0u);
        EXPECT_EQ(num_violations, 0u);
        EXPECT_TRUE(arena.arena->freed || arena.arena->retired.raw);
    }
    unpoison_memory(shared->memory, sizeof(shared->memory));
    munmap(shared, sizeof(Shared));
}

TEST(FastArenaDeathTest, Misuse) {
    TestArena arena{1024};
    EXPECT_ASSERT((void)arena.view.allocate(0, 16), "size is zero");
    EXPECT_ASSERT((void)arena.view.allocate(16, 48), "invalid alignment");
    EXPECT_ASSERT((void)arena.view.allocate(16, 0), "invalid alignment");
    EXPECT_DEATH(arena.view.reclaim(), "resource that is not retired");
    void* ptr = arena.view.allocate(16, 16);
    EXPECT_ASSERT(arena.view.divide(ptr, {}), "batch is empty");
    EXPECT_ASSERT(arena.view.divide(ptr, {1, 16, 48}), "invalid distance");
    EXPECT_ASSERT(arena.view.divide(ptr, {1, 33, 32}), "invalid distance");
    EXPECT_DEATH(arena.view.reset(), "reset of an arena that is in use");
}

TEST(FastArenaDeathTest, UnusedMemoryIsPoisoned) {
    if constexpr (conf_asan_enabled) {
        TestArena arena{1024};
        volatile char* memory = arena.memory;
        EXPECT_DEATH(memory[0] = 1, "use-after-poison");
        void* ptr = arena.view.allocate(20, 16);
        memory[0] = 1;
        memory[19] = 1;
        EXPECT_DEATH(memory[20] = 1, "use-after-poison");
        arena.view.deallocate(ptr, 20);
        EXPECT_DEATH(memory[0] = 1, "use-after-poison");

        ptr = arena.view.allocate(16, 16);
        memory[32] = 1;
        (void)arena.view.retire(ptr, 16);
        EXPECT_DEATH(memory[32] = 1, "use-after-poison");
        arena.view.reclaim();
        arena.view.reset();
        EXPECT_DEATH(memory[19] = 1, "use-after-poison");

        const BatchLayout batch{3, 20, 64};
        arena.view.divide(arena.view.allocate(batch.total_size(), 64), batch);
        for (uint i = 0; i < 3; i++) {
            memory[i * 64] = 1;
            memory[i * 64 + 19] = 1;
            EXPECT_DEATH(memory[i * 64 + 20] = 1, "use-after-poison");
            EXPECT_DEATH(memory[i * 64 + 63] = 1, "use-after-poison");
        }
    }
}

// The owner allocates from several arenas and passes the memory to other threads, they verify the content and retire it.
// Nothing but retire-reclaim synchronizes these threads with the owner, so tsan verifies its memory orders:
// the slots are acquire-release only on the way from the owner.
static void test_concurrent_retire(bool with_shadow) {
    constexpr uint num_retiring = 4;
    constexpr uint num_slots = 64;
    constexpr uint64 num_allocations = 300000;

    // stored at the beginning of an allocation
    struct Content {
        uint64 size;
        uint64 value;

        uint64* values() {
            return (uint64*)this + 1;
        }

        uint64 num_values() const {
            return size / 8 - 1;
        }
    };

    Owner owner;
    RetireReclaimView root{&owner.root};
    TestArena arenas[] = {
        TestArena{1 << 13, with_shadow, 0, &owner},
        TestArena{1 << 13, with_shadow, 0, &owner},
        TestArena{1 << 13, with_shadow, 0, &owner},
    };
    std::atomic<Content*> slots[num_slots]{};
    std::atomic<bool> done{false};
    uint64 num_resets = 0;

    run_threads(num_retiring + 1, [&](uint thread) {
        std::minstd_rand random{thread + 1};
        if (thread < num_retiring) {
            while (true) {
                bool stop = done.load(std::memory_order_acquire);
                bool found = false;
                for (auto& slot : slots) {
                    Content* content = slot.exchange(nullptr, std::memory_order_acquire);
                    if (!content) {
                        continue;
                    }
                    found = true;
                    uint64 size = content->size;
                    for (uint64 i = 0; i < content->num_values(); i++) {
                        EXPECT_EQ(content->values()[i], content->value);
                    }
                    auto* arena = std::ranges::find_if(arenas, [&](TestArena& arena) {
                        return arena.offset_of(content) < arena.size;
                    });
                    auto* arena_owner = arena->view.header().owner<Owner>();
                    if (!arena->view.retire(content, size).retired()) {
                        auto previous = RetireReclaimView{&arena_owner->root}
                            .retire_ptr(&arena->handle, SimpleBackoff{}, ChunkRetireOps{});
                        EXPECT_TRUE(previous.retired());
                    }
                }
                if (stop && !found) {
                    return;
                }
            }
        }

        auto reclaim = [&] {
            RetiredChunks retired{root.reclaim().ptr<ChunkHandle>()};
            while (auto* arena = (FastArena*)retired.pop()) {
                FastArenaView view{arena};
                view.reclaim();
                if (view.resettable()) {
                    view.reset();
                    num_resets++;
                }
            }
        };
        TimeLimit limit;
        for (uint64 i = 0; i < num_allocations;) {
            uint64 size = 16 + random() % 16 * 8;
            uint64 alignment = uint64{16} << random() % 4;
            auto* arena = std::ranges::find_if(arenas, [&](TestArena& arena) {
                return arena.view.can_allocate(size, alignment);
            });
            if (arena == std::end(arenas)) {
                reclaim();
                if (!limit.wait()) {
                    break;
                }
                continue;
            }
            auto* content = (Content*)arena->view.allocate(size, alignment);
            content->size = size;
            for (uint64 j = 0; j < content->num_values(); j++) {
                content->values()[j] = i;
            }
            i++;
            auto& slot = slots[random() % num_slots];
            if (slot.load(std::memory_order_relaxed)) {
                arena->view.deallocate(content, size);
                if (arena->view.resettable()) {
                    arena->view.reset();
                    num_resets++;
                }
            } else {
                slot.store(content, std::memory_order_release);
            }
        }
        done.store(true, std::memory_order_release);
        limit = {};
        do {
            reclaim();
        } while (!std::ranges::all_of(arenas, [](TestArena& arena) { return arena.view.resettable(); }) && limit.wait());
    });
    EXPECT_GT(num_resets, 100u);
    for (TestArena& arena : arenas) {
        EXPECT_EQ(arena.handle.freed, arena.handle.top) << "memory is lost";
        EXPECT_EQ(arena.handle.retired.raw, 0u);
    }
}

TEST(FastArena, ConcurrentRetire) {
    test_concurrent_retire(false);
}

TEST(FastArena, ConcurrentRetireWithShadow) {
    test_concurrent_retire(true);
}

// The only allocation of an arena is freed by another thread and allocated again right after that. If the record was changed after the memory
// is given back it would be the record of the next allocation: either the memory looks given out twice or the record has a wrong size.
TEST(FastArena, ReuseRightAfterRetireWithShadow) {
    constexpr uint64 num_allocations = 500000;
    TestArena arena{32, true};
    std::atomic<uint64> size{0}; // zero if there is nothing to free
    std::atomic<bool> done{false};
    run_threads(2, [&](uint thread) {
        if (thread == 0) {
            while (!done.load(std::memory_order_relaxed)) {
                if (uint64 freed_size = size.exchange(0, std::memory_order_acquire)) {
                    (void)arena.view.retire(arena.memory, freed_size);
                }
            }
            return;
        }
        TimeLimit limit;
        for (uint64 i = 0; i < num_allocations; i++) {
            uint64 next_size = 1 + i % 32;
            EXPECT_EQ(arena.view.allocate(next_size, 32), arena.memory);
            size.store(next_size, std::memory_order_release);
            for (uint64 spins = 1; !RetireReclaimView{&arena.handle.retired}.any_retired(); spins++) {
                if (spins % 1024 == 0 && !limit.wait()) {
                    done.store(true, std::memory_order_relaxed);
                    FAIL() << "the memory is not freed";
                }
            }
            arena.view.reclaim();
            arena.view.reset();
        }
        done.store(true, std::memory_order_relaxed);
    });
}
