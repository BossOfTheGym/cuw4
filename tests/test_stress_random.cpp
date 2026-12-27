// Random allocations of one thread: the whole range of sizes and alignments, exhaustion and recovery.

#include <map>
#include <vector>

#include <gtest/gtest.h>
#include <sys/resource.h>

#include "common/configs.hpp"
#include "common/fresh_process.hpp"
#include "common/workload.hpp"

using namespace cuw4;

namespace {
    struct StressRandom : testing::TestWithParam<TestConfig> {};
}

INSTANTIATE_TEST_SUITE_P(Config, StressRandom, testing::ValuesIn(test_configs), [](const auto& info) { return info.param.name; });

TEST_P(StressRandom, SegmentsAreUsed) {
    expect_fresh_success(GetParam().text, [] {
        return pools_are_used() == GetParam().segments && segment_arenas_are_used() == GetParam().segments;
    });
}

// A model knows all live allocations and finds every overlap immediately.
TEST_P(StressRandom, Model) {
    expect_fresh_success(GetParam().text, [] {
        start_watchdog();
        constexpr uint64 max_live_bytes = 60 << 20;
        RequestSource source{1, ~uint64{}, GetParam().cutoff};
        std::map<const char*, Allocation> live;
        std::vector<const char*> order; // for a random choice
        uint64 live_bytes = 0;
        uint64 num_allocated = 0;
        uint64 num_freed = 0;

        auto free_random = [&] {
            size_t index = source.random() % order.size();
            auto node = live.find(order[index]);
            order[index] = order.back();
            order.pop_back();
            live_bytes -= node->second.size;
            node->second.destroy();
            live.erase(node);
            num_freed++;
        };

        for (uint64 i = 0; i < 100000 * test_scale(); i++) {
            // the amount of live memory goes up and down
            bool grow = i / 5000 % 2;
            if (!order.empty() && (live_bytes > max_live_bytes || source.random() % 100 < (grow ? 40u : 60u))) {
                free_random();
                continue;
            }
            Allocation allocation = source.allocate();
            if (!allocation) {
                // the heap is almost full
                JOB_CHECK(!order.empty());
                free_random();
                continue;
            }
            auto* begin = (const char*)allocation.ptr;
            auto next = live.lower_bound(begin);
            JOB_CHECK(next == live.end() || begin + allocation.size <= next->first);
            JOB_CHECK(next == live.begin() || std::prev(next)->first + std::max<uint64>(std::prev(next)->second.size, 1) <= begin);
            live.emplace_hint(next, begin, allocation);
            order.push_back(begin);
            live_bytes += allocation.size;
            num_allocated++;
        }
        while (!order.empty()) {
            free_random();
        }

        cuw4_thread_stats_t stats = thread_stats();
        JOB_CHECK(stats.allocated.count == num_allocated && stats.freed.count == num_freed);
        JOB_CHECK(stats.allocated.bytes == stats.freed.bytes && stats.freed_remotely.count == 0);
        require_everything_returned(GetParam().retain);
        return true;
    });
}

namespace {
    // 8 regions of 4 MiB
    constexpr const char* tiny_heap =
        "[allocator]\n"
        "size_cutoff_log2 = 12\n"
        "[rca]\n"
        "region_size_log2 = 22\n"
        "min_chunk_size_log2 = 14\n"
        "max_chunk_size_log2 = 21\n"
        "splits_log2 = 1\n"
        "[pool]\n"
        "max_size_log2 = 12\n"
        "segment_size_log2 = 13\n"
        "[segment_arena]\n"
        "max_size_log2 = 12\n"
        "segment_size_log2 = 13\n";

    // Allocates until there is no memory.
    std::vector<Allocation> exhaust(uint64 size, uint64 alignment = 16) {
        std::vector<Allocation> allocations;
        while (Allocation allocation = Allocation::create(CUW4_CATEGORY_GENERAL, size, alignment, (uint32)allocations.size())) {
            allocations.push_back(allocation);
        }
        require_no_overlaps(allocations);
        return allocations;
    }
}

// Every chunk that fits is used, everything can be allocated again.
TEST(StressExhaustion, AllMemoryCanBeUsedAgain) {
    expect_fresh_success(tiny_heap, [] {
        start_watchdog();
        Random random{1};
        for (uint32 round = 0; round < 3; round++) {
            for (uint64 size : {1 << 21, 1 << 14, (1 << 14) + 1, 100000, 4096, 1000}) {
                for (uint64 alignment : {16, 4096}) {
                    std::vector<Allocation> allocations = exhaust(size, alignment);
                    uint64 expected_chunks = 0;
                    for (uint32 region = 0; region < 8; region++) {
                        expected_chunks += (uint64{1} << (14 + region)) >= size ? 1 << (8 - region) : 0;
                    }
                    JOB_CHECK(used_chunks(allocator_stats()) == expected_chunks);
                    // nothing else has a chance
                    JOB_CHECK(!cuw4_alloc_long_term(size, alignment));

                    std::shuffle(allocations.begin(), allocations.end(), random);
                    // a half is enough for something
                    size_t half = allocations.size() / 2;
                    for (size_t i = half; i < allocations.size(); i++) {
                        allocations[i].destroy();
                    }
                    allocations.resize(half);
                    for (Allocation& allocation : allocations) {
                        allocation.destroy();
                    }
                }
            }
        }
        require_everything_returned();
        return true;
    });
}

// The system refuses to give memory. Everything works again when there is some.
TEST(StressExhaustion, CommitFailure) {
    if (conf_asan_enabled || conf_tsan_enabled) {
        GTEST_SKIP() << "sanitizers do not work with the limit of memory";
    }
    expect_fresh_success("", [] {
        start_watchdog();
        JOB_CHECK(cuw4_alloc(16, 16));
        for (uint32 round = 0; round < 3; round++) {
            rlimit old_limit{};
            JOB_CHECK(getrlimit(RLIMIT_DATA, &old_limit) == 0);
            // room for the test itself and for some chunks
            rlimit limit{.rlim_cur = 200 << 20, .rlim_max = old_limit.rlim_max};
            JOB_CHECK(setrlimit(RLIMIT_DATA, &limit) == 0);
            std::vector<Allocation> allocations;
            allocations.reserve(1000);
            while (Allocation allocation = Allocation::create(CUW4_CATEGORY_GENERAL, 1 << 20, 16, 1)) {
                JOB_CHECK(allocations.size() < 1000);
                allocations.push_back(allocation);
            }
            JOB_CHECK(allocations.size() > 50);
            for (Allocation& allocation : allocations) {
                allocation.destroy();
            }
            cuw4_reclaim();
            JOB_CHECK(used_chunks(allocator_stats()) == 1);
            JOB_CHECK(setrlimit(RLIMIT_DATA, &old_limit) == 0);
            // the chunks that were refused are not lost
            Allocation big = Allocation::create(CUW4_CATEGORY_GENERAL, 1 << 26, 16, 1);
            JOB_CHECK(big);
            big.destroy();
            cuw4_reclaim();
        }
        return true;
    });
}
