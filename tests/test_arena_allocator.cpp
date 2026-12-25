#include "cuw4/arena/arena_allocator.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <random>
#include <unordered_map>
#include <vector>

#include "common/arenas.hpp"
#include "common/checks.hpp"
#include "common/threads.hpp"
#include "cuw4/arena/arena_list.hpp"
#include "cuw4/arena/step_split_bins.hpp"

using namespace cuw4;

namespace {
    void append_list(std::vector<FastArena*>& arenas, ListEntry* list) {
        for (ListEntry* entry = list_head(list); entry; entry = list_next(list, entry)) {
            arenas.push_back(entry_to_arena(entry));
        }
    }

    template<uint64 num_arena_groups>
    struct ListTraits {
        using Store = ArenaList;
        using View = ArenaListView;

        static constexpr uint64 num_groups = num_arena_groups;
        static constexpr uint64 max_arena_size = 1 << 21;
        static constexpr uint64 max_size = 1 << 14;
        // Whether arenas that are not the current one are found when the current one cannot serve a request. The contract does not
        // require it, but this is what most stores are for.
        static constexpr bool finds_listed = true;

        static View create(Store* store) {
            return View::create(Memory::from(store), {num_groups});
        }

        // everything except the current arena, the structure is verified by the way
        static std::vector<FastArena*> listed(Store& store) {
            std::vector<FastArena*> arenas;
            for (uint64 group = 0; group < num_groups; group++) {
                uint64 first = arenas.size();
                append_list(arenas, &store.spare[group]);
                for (uint64 i = first; i < arenas.size(); i++) {
                    EXPECT_EQ(arenas[i]->group, group);
                }
            }
            append_list(arenas, &store.exhausted);
            return arenas;
        }

        // verifies that a request was not rejected in vain
        static void check_rejected(Store& store, uint64 size, uint64 alignment) {
            for (ListEntry& list : store.spare) {
                std::vector<FastArena*> spare;
                append_list(spare, &list);
                if (spare.size() <= conf_arena_list_probes) {
                    for (FastArena* arena : spare) {
                        EXPECT_FALSE(FastArenaView{arena}.can_allocate(size, alignment));
                    }
                }
            }
        }
    };

    template<uint64 max_arena_size_log2, uint64 num_arena_groups>
    struct BinsTraits {
        using Store = StepSplitBins;
        using View = StepSplitBinsView;

        static constexpr uint64 num_groups = num_arena_groups;
        static constexpr uint64 max_arena_size = 1 << 21; // arenas may be smaller than the maximum of the store
        static constexpr uint64 max_size = 1 << 20;
        static constexpr bool finds_listed = true;

        static View create(Store* store) {
            return View::create(Memory::from(store), {max_arena_size_log2, num_groups});
        }

        static std::vector<FastArena*> listed(Store& store) {
            std::vector<FastArena*> arenas;
            for (uint64 group = 0; group < num_groups; group++) {
                for (uint64 bin = 0; bin < StepSplit::num_bins; bin++) {
                    uint64 first = arenas.size();
                    append_list(arenas, &store.bins[group][bin]);
                    EXPECT_EQ(store.present[group].get(bin), arenas.size() > first);
                    for (uint64 i = first; i < arenas.size(); i++) {
                        EXPECT_EQ(store.step_split.bin(FastArenaView{arenas[i]}.remaining()), bin);
                        EXPECT_EQ(arenas[i]->group, group);
                    }
                }
            }
            return arenas;
        }

        static void check_rejected(Store& store, uint64 size, uint64 alignment) {
            uint64 worst_size = size + alignment - conf_min_alignment;
            uint64 split = intpow2(max_arena_size_log2 - 17);
            for (FastArena* arena : listed(store)) {
                EXPECT_LT(FastArenaView{arena}.remaining(), worst_size + worst_size / 8 + split);
            }
        }
    };

    struct Allocation {
        static constexpr uint64 checked_size = 256;

        // big allocations are filled only at both ends
        void fill() const {
            std::memset(ptr, value, std::min(size, checked_size));
            std::memset(ptr + size - std::min(size, checked_size), value, std::min(size, checked_size));
        }

        bool intact() const {
            auto check = [this](char byte) { return byte == value; };
            uint64 checked = std::min(size, checked_size);
            return std::all_of(ptr, ptr + checked, check) && std::all_of(ptr + size - checked, ptr + size, check);
        }

        char* ptr;
        uint64 size;
        char value;
        FastArena* arena;
    };

    template<class T>
    struct ArenaAllocatorTest : testing::Test {
        FastArena* new_arena(uint64 size, bool with_shadow = false) {
            auto group = (uint32)(chunks.size() % T::num_groups);
            return &chunks.emplace_back(std::make_unique<ArenaChunk>(&root, size, with_shadow, group))->arena;
        }

        ArenaRoot root;
        std::vector<std::unique_ptr<ArenaChunk>> chunks;
        typename T::Store store;
        ArenaAllocatorView<typename T::View> allocator{T::create(&store)};
    };

    template<class T>
    using ArenaAllocatorDeathTest = ArenaAllocatorTest<T>;

    using Stores = testing::Types<ListTraits<1>, ListTraits<8>, BinsTraits<21, 1>, BinsTraits<30, 1>, BinsTraits<21, 8>>;
}

TYPED_TEST_SUITE(ArenaAllocatorTest, Stores);
TYPED_TEST_SUITE(ArenaAllocatorDeathTest, Stores);

TYPED_TEST(ArenaAllocatorTest, AllocateFromNewArena) {
    auto& allocator = this->allocator;
    EXPECT_EQ(allocator.allocate(16, 16), nullptr);
    FastArena* arena = this->new_arena(4096);
    void* memory = FastArenaView{arena}.memory();
    EXPECT_EQ(allocator.allocate_from(arena, 100, 4096), memory);
    EXPECT_EQ(allocator.store.current(), arena);
    EXPECT_EQ(allocator.allocate(16, 256), advance_ptr(memory, 256));
    EXPECT_EQ(allocator.allocate(4096, 16), nullptr);
    EXPECT_EQ(allocator.store.num_arenas(), 1u);
}

TYPED_TEST(ArenaAllocatorTest, CurrentArenaIsResetInPlace) {
    auto& allocator = this->allocator;
    FastArena* arena = this->new_arena(4096);
    void* ptr = allocator.allocate_from(arena, 4000, 16);
    for (uint i = 0; i < 3; i++) {
        EXPECT_EQ(allocator.take_idle(), nullptr);
        EXPECT_EQ(allocator.deallocate(arena, ptr, 4000), nullptr);
        EXPECT_TRUE(FastArenaView{arena}.empty());
        EXPECT_EQ(allocator.allocate(4000, 16), ptr);
    }
    EXPECT_EQ(allocator.deallocate(arena, ptr, 4000), nullptr);
    EXPECT_EQ(allocator.take_idle(), arena);
    EXPECT_EQ(allocator.take_idle(), nullptr);
    EXPECT_EQ(allocator.store.num_arenas(), 0u);
}

TYPED_TEST(ArenaAllocatorTest, OtherArenaIsReturned) {
    auto& allocator = this->allocator;
    FastArena* a = this->new_arena(4096);
    FastArena* b = this->new_arena(4096);
    void* a_ptr = allocator.allocate_from(a, 1024, 16);
    void* b_ptrs[] = {allocator.allocate_from(b, 1024, 16)};
    ASSERT_EQ(allocator.store.current(), a);
    EXPECT_EQ(allocator.deallocate(b, b_ptrs[0], 1024), b);
    EXPECT_TRUE(FastArenaView{b}.empty());
    EXPECT_EQ(allocator.store.num_arenas(), 1u);

    // a returned arena may be used again
    b_ptrs[0] = allocator.allocate_from(b, 1024, 16);
    this->root.retire(b, b_ptrs[0], 1024);
    this->root.retire(a, a_ptr, 1024);
    RetiredArenas retired = this->root.reclaim();
    EXPECT_EQ(allocator.reclaim(retired.pop()), nullptr);
    EXPECT_EQ(allocator.reclaim(retired.pop()), b);
    EXPECT_EQ(retired.pop(), nullptr);
    EXPECT_EQ(allocator.take_idle(), a);
}

// The allocation that fills the arena up succeeds, the arena is replaced afterwards.
TYPED_TEST(ArenaAllocatorTest, FullArena) {
    auto& allocator = this->allocator;
    FastArena* arena = this->new_arena(4096, true);
    void* ptrs[] = {allocator.allocate_from(arena, 2048, 16), allocator.allocate(2048, 16)};
    ASSERT_TRUE(ptrs[1]);
    EXPECT_EQ(allocator.allocate(16, 16), nullptr);

    FastArena* other = this->new_arena(4096, true);
    ASSERT_TRUE(allocator.allocate_from(other, 16, 16));
    EXPECT_EQ(allocator.store.current(), other);
    EXPECT_EQ(allocator.deallocate(arena, ptrs[0], 2048), nullptr);
    EXPECT_EQ(allocator.deallocate(arena, ptrs[1], 2048), arena);
    EXPECT_EQ(FastArenaView{arena}.remaining(), 4096u);

    // filled up by the very first allocation
    FastArena* tiny = this->new_arena(4096, true);
    void* ptr = allocator.allocate_from(tiny, 4096, 16);
    EXPECT_EQ(allocator.store.num_arenas(), 2u);
    EXPECT_EQ(allocator.deallocate(tiny, ptr, 4096), tiny);
}

// The owner allocates and frees at random, the memory is verified to belong only to one allocation at a time.
// Arenas have different sizes, some of them have a shadow. A part of frees goes through retire-reclaim.
TYPED_TEST(ArenaAllocatorTest, RandomOperations) {
    using T = TypeParam;
    constexpr uint64 num_operations = 60000;

    std::minstd_rand random{42};
    auto& allocator = this->allocator;
    auto& store = allocator.store;
    std::vector<Allocation> allocations;
    std::unordered_map<FastArena*, uint64> used; // stored arenas, count of allocations, retired ones included
    std::unordered_map<FastArena*, uint64> retired;
    std::vector<FastArena*> free_arenas;
    uint64 num_new = 0, num_returned = 0, num_acquired = 0;

    auto check_store = [&] {
        std::vector<FastArena*> arenas = T::listed(this->store);
        for (FastArena* arena : arenas) {
            ASSERT_NE(arena, store.current());
            ASSERT_FALSE(FastArenaView{arena}.resettable());
        }
        if (store.current()) {
            arenas.push_back(store.current());
        }
        ASSERT_EQ(arenas.size(), store.num_arenas());
        ASSERT_EQ(arenas.size(), used.size());
        for (FastArena* arena : arenas) {
            ASSERT_TRUE(used.contains(arena));
            ASSERT_EQ(FastArenaView{arena}.empty(), used[arena] == 0);
        }
    };
    // result of a free that has left the given number of allocations in the arena
    auto check_returned = [&](FastArena* arena, FastArena* returned) {
        bool expected = used[arena] == 0 && arena != store.current();
        ASSERT_EQ(returned, expected ? arena : nullptr);
        if (returned) {
            used.erase(arena);
            free_arenas.push_back(arena);
            num_returned++;
        }
    };
    auto allocate = [&] {
        uint64 size = 1 + random() % (uint64{16} << random() % (intlog2(T::max_size) - 3));
        uint64 alignment = random() % 4 ? 16 : uint64{1} << random() % 13;
        FastArena* previous = store.current();
        auto* ptr = (char*)allocator.allocate(size, alignment);
        FastArena* arena = nullptr;
        if (ptr) {
            num_acquired += previous != store.current();
            for (auto& [candidate, count] : used) {
                FastArenaView view{candidate};
                if ((uint64)subptr(ptr, view.memory()) < view.memory_size()) {
                    arena = candidate;
                }
            }
            ASSERT_TRUE(arena);
        } else {
            T::check_rejected(this->store, size, std::max(alignment, conf_min_alignment));
            ASSERT_FALSE(store.current() && FastArenaView{store.current()}.can_allocate(size, alignment));
            auto found = std::ranges::find_if(free_arenas, [&](FastArena* arena) {
                return FastArenaView{arena}.memory_size() >= size;
            });
            if (found != free_arenas.end()) {
                arena = *found;
                free_arenas.erase(found);
            } else {
                uint64 min_arena_size = std::max(std::bit_ceil(size), uint64{1} << 14);
                uint64 arena_size = std::min(min_arena_size << random() % 6, T::max_arena_size);
                arena = this->new_arena(arena_size, random() % 2);
                num_new++;
            }
            ptr = (char*)allocator.allocate_from(arena, size, alignment);
        }
        ASSERT_TRUE(is_aligned(ptr, alignment));
        FastArenaView view{arena};
        ASSERT_LE((uint64)subptr(ptr, view.memory()) + size, view.memory_size());
        used[arena]++;
        allocations.push_back({ptr, size, (char)random(), arena});
        allocations.back().fill();
    };
    auto free = [&](bool retire) {
        std::swap(allocations[random() % allocations.size()], allocations.back());
        Allocation allocation = allocations.back();
        allocations.pop_back();
        ASSERT_TRUE(allocation.intact());
        if (retire) {
            ArenaRoot::retire(allocation.arena, allocation.ptr, allocation.size);
            retired[allocation.arena]++;
        } else {
            FastArena* returned = allocator.deallocate(allocation.arena, allocation.ptr, allocation.size);
            used[allocation.arena]--;
            check_returned(allocation.arena, returned);
        }
    };
    auto reclaim = [&] {
        RetiredArenas list = this->root.reclaim();
        while (FastArena* arena = list.pop()) {
            FastArena* returned = allocator.reclaim(arena);
            used[arena] -= retired[arena];
            retired.erase(arena);
            check_returned(arena, returned);
        }
        ASSERT_TRUE(retired.empty());
    };

    for (uint64 i = 0; i < num_operations && !this->HasFailure(); i++) {
        // phases of growth and shrinkage
        uint64 allocate_percent = i / 5000 % 2 ? 40 : 58;
        if (allocations.empty() || random() % 100 < allocate_percent) {
            allocate();
        } else {
            free(random() % 3 == 0);
        }
        if (random() % 64 == 0) {
            reclaim();
        }
        if (random() % 256 == 0) {
            if (FastArena* idle = allocator.take_idle()) {
                ASSERT_EQ(used[idle], 0u);
                used.erase(idle);
                free_arenas.push_back(idle);
            }
        }
        if (i % 16 == 0) {
            check_store();
        }
    }
    while (!allocations.empty() && !this->HasFailure()) {
        free(random() % 3 == 0);
    }
    reclaim();
    check_store();
    ASSERT_LE(store.num_arenas(), 1u);
    if (store.num_arenas()) {
        ASSERT_NE(allocator.take_idle(), nullptr);
    }
    EXPECT_EQ(store.num_arenas(), 0u);

    // the test has reached all interesting paths
    EXPECT_GT(num_new, 20u);
    EXPECT_GT(num_returned, 100u);
    if (T::finds_listed) {
        EXPECT_GT(num_acquired, 20u);
    }
}

TYPED_TEST(ArenaAllocatorDeathTest, ArenaIsTooSmall) {
    FastArena* arena = this->new_arena(4096);
    EXPECT_DEATH((void)this->allocator.allocate_from(arena, 4097, 16), "arena cannot serve the request");
}

// Other threads retire memory of arenas that are in use, in lists, or on their way to be returned. An arena that is returned
// starts a new life, so tsan would see a thread that still works with it.
TYPED_TEST(ArenaAllocatorTest, ConcurrentRetire) {
    constexpr uint num_retiring = 3;
    constexpr uint64 num_allocations = 200000;
    constexpr uint64 min_returned = 100;

    // stored at the beginning of an allocation
    struct Content {
        FastArena* arena;
        uint64 size;
    };

    auto& allocator = this->allocator;
    std::atomic<Content*> slots[64]{};
    std::atomic<bool> done{false};
    uint64 num_returned = 0;

    run_threads(num_retiring + 1, [&](uint thread) {
        if (thread < num_retiring) {
            bool stop = false, found = true;
            while (!stop || found) {
                stop = done.load(std::memory_order_acquire);
                found = false;
                for (auto& slot : slots) {
                    if (Content* content = slot.exchange(nullptr, std::memory_order_acquire)) {
                        found = true;
                        ArenaRoot::retire(content->arena, content, content->size);
                    }
                }
            }
            return;
        }

        std::vector<FastArena*> free_arenas;
        for (uint i = 0; i < 16; i++) {
            free_arenas.push_back(this->new_arena(1 << 14, i % 2));
        }
        auto take_back = [&](FastArena* arena) {
            if (arena) {
                arena_to_chunk(arena)->create_arena();
                free_arenas.push_back(arena);
                num_returned++;
            }
        };
        auto reclaim = [&] {
            RetiredArenas retired = this->root.reclaim();
            while (FastArena* arena = retired.pop()) {
                take_back(allocator.reclaim(arena));
            }
        };

        // How much the other threads retire depends on the scheduler, so the owner works until enough arenas are returned.
        TimeLimit limit;
        std::minstd_rand random{1};
        for (uint64 i = 0; i < num_allocations || num_returned <= min_returned;) {
            if (i >= num_allocations && !limit.wait()) {
                break;
            }
            uint64 size = 16 + random() % 1000;
            uint64 alignment = uint64{16} << random() % 5;
            void* ptr = allocator.allocate(size, alignment);
            if (!ptr) {
                reclaim();
                if (free_arenas.empty()) {
                    if (!limit.wait()) {
                        break;
                    }
                    continue;
                }
                ptr = allocator.allocate_from(free_arenas.back(), size, alignment);
                free_arenas.pop_back();
            }
            i++;
            auto* chunk = std::ranges::find_if(this->chunks, [&](auto& chunk) {
                return (uint64)subptr(ptr, chunk->memory) < chunk->size;
            })->get();
            auto* content = new (ptr) Content{&chunk->arena, size};
            auto& slot = slots[random() % std::size(slots)];
            if (slot.load(std::memory_order_relaxed)) {
                take_back(allocator.deallocate(&chunk->arena, content, size));
            } else {
                slot.store(content, std::memory_order_release);
            }
        }
        done.store(true, std::memory_order_release);
        limit = {};
        while (allocator.store.num_arenas() && limit.wait()) {
            reclaim();
            take_back(allocator.take_idle());
        }
        EXPECT_EQ(free_arenas.size(), this->chunks.size()) << "arenas are lost";
    });
    EXPECT_GT(num_returned, min_returned);
}
