// Memory consumption of a program that works for a long time and always keeps the same amount of memory.

#include <latch>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include "common/configs.hpp"
#include "common/fresh_process.hpp"
#include "common/threads.hpp"
#include "common/workload.hpp"
#include "cuw4/core/alloc_shadow.hpp"

using namespace cuw4;

namespace {
    struct StressMemory : testing::TestWithParam<TestConfig> {};

    // Sanitizers have their own memory that grows, nothing can be said about the memory of the program then.
    constexpr bool can_measure_resident = !conf_asan_enabled && !conf_tsan_enabled;

    uint64 resident_bytes() {
        if (!can_measure_resident) {
            return 0;
        }
        char text[128]{};
        int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
        JOB_REQUIRE(fd >= 0 && read(fd, text, sizeof(text) - 1) > 0);
        close(fd);
        uint64 total = 0;
        uint64 resident = 0;
        JOB_REQUIRE(sscanf(text, "%lu %lu", &total, &resident) == 2);
        return resident * getpagesize();
    }

    uint64 committed_bytes(const cuw4_rca_stats& rca, uint64 max_chunk_size) {
        uint64 bytes = 0;
        for (uint32 i = 0; i < rca.num_regions; i++) {
            bytes += rca.regions[i].committed * (max_chunk_size >> (rca.num_regions - 1 - i));
        }
        return bytes;
    }

    uint64 committed_bytes() {
        cuw4_allocator_stats_t stats = allocator_stats();
        return committed_bytes(stats.rca, cuw4_max_alloc_size()) + committed_bytes(stats.rca_huge, cuw4_max_alloc_size_huge());
    }
}

INSTANTIATE_TEST_SUITE_P(Config, StressMemory, testing::ValuesIn(test_configs), [](const auto& info) { return info.param.name; });

// Threads replace random allocations, partly of each other, and die from time to time.
TEST_P(StressMemory, SteadyWorkload) {
    expect_fresh_success(GetParam().text, [] {
        start_watchdog();
        constexpr uint num_threads = 4;
        constexpr uint32 num_epochs = 10;
        constexpr uint32 max_windows = 50;
        LiveTable* table = LiveTable::create();
        uint64 seed = 0;
        auto work = [&] {
            run_threads(num_threads, [&](uint thread) {
                RequestSource source{seed * num_threads + thread, 1 << 16, GetParam().cutoff};
                for (uint64 i = 0; i < 10000 * test_scale(); i++) {
                    table->random_operation(source);
                }
            });
            seed++;
        };
        cuw4_free(cuw4_alloc(16, 16), 16, 16);
        const uint64 initial_resident = resident_bytes();

        // Memory goes up and down, the peak depends on the scheduler. If there is a leak every window has a higher peak than all the
        // previous ones, otherwise it stops growing.
        constexpr uint64 noise = 1 << 20;
        uint64 committed = 0;
        uint64 resident = 0;
        bool growing = true;
        for (uint32 window = 0; window < max_windows && growing; window++) {
            uint64 window_committed = 0;
            uint64 window_resident = 0;
            for (uint32 epoch = 0; epoch < num_epochs; epoch++) {
                work();
                window_committed = std::max(window_committed, committed_bytes());
                window_resident = std::max(window_resident, resident_bytes());
            }
            growing = window_committed > committed || window_resident > resident + noise;
            committed = std::max(committed, window_committed);
            resident = std::max(resident, window_resident);
        }
        if (growing) {
            fprintf(stderr, "memory is still growing after %u windows: committed %lu, resident %lu\n", max_windows, committed, resident);
            return false;
        }

        table->drain();
        require_everything_returned(GetParam().retain);
        // what remains besides retained chunks and their shadows is metadata
        bool has_shadow = std::string_view{GetParam().text}.find("alloc_shadow = on") != std::string_view::npos;
        uint64 retained = committed_bytes() + (has_shadow ? alloc_shadow_size(committed_bytes()) : 0);
        JOB_CHECK(resident_bytes() <= initial_resident + retained + (16 << 20));
        return true;
    });
}
