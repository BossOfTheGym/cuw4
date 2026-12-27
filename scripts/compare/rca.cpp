// Threads allocate and deallocate chunks of 2 MiB and do nothing else, there are no thread caches: the worst case for the rca. The
// chunks are not touched. Prints ns that a thread spends on a pair.
//
//     g++ -std=c++20 -O3 -DNDEBUG -Icuw4/include -I<build>/cuw4/include -o build/rca scripts/compare/rca.cpp
//     build/rca <threads> <milliseconds> on|off [cpu ...]      on: released chunks are retained, thread i takes the cpu number i

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <thread>
#include <vector>

#include <sched.h>

#include "cuw4/core/region_chunk_allocator.hpp"

using namespace cuw4;

namespace {
    Memory reserve(uint64 size, uint64 alignment, bool commit) {
        VMemRange range = size ? vmem_reserve(size, alignment, HeapSharing::Private) : VMemRange{};
        if (size && (!range || (commit && !vmem_commit(range.ptr, align(size, vmem_page_size()), HeapSharing::Private)))) {
            perror("no memory");
            exit(1);
        }
        return {range.ptr, size};
    }

    RegionChunkAllocatorView create_rca(bool retain) {
        // as in cuw4.conf
        RegionChunkAllocatorConfig config{.rca = {
            .region_size_log2 = 36,
            .min_chunk_size_log2 = 21,
            .max_chunk_size_log2 = 26,
            .page_size_log2 = 12,
            .retain = retain,
        }};
        const RcaLayout layout = rca_layout(config.rca, config.diagnostics);
        config.regions = reserve(layout.regions_size, layout.regions_alignment, false);
        config.handles = reserve(layout.handles_size, 1, true);
        config.links = reserve(layout.links_size, 1, true);
        return RegionChunkAllocatorView::create(reserve(sizeof(RegionChunkAllocator), 1, true), config);
    }
}

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <threads> <milliseconds> on|off [cpu ...]\n", argv[0]);
        return 2;
    }
    const uint32 num_threads = (uint32)atoi(argv[1]);
    const auto duration = std::chrono::milliseconds{atoi(argv[2])};
    RegionChunkAllocatorView rca = create_rca(strcmp(argv[3], "on") == 0);

    struct alignas(conf_cacheline_pair) Worker {
        std::atomic<uint64> num_pairs{};
    };
    std::vector<Worker> workers(num_threads);
    std::atomic<bool> stopped{};
    std::vector<std::thread> threads;
    for (uint32 id = 0; id < num_threads; id++) {
        threads.emplace_back([&, id] {
            if (4 + (int)id < argc) {
                cpu_set_t cpus;
                CPU_ZERO(&cpus);
                CPU_SET(atoi(argv[4 + id]), &cpus);
                sched_setaffinity(0, sizeof(cpus), &cpus);
            }
            for (uint64 num_pairs = 1; !stopped.load(std::memory_order_relaxed); num_pairs++) {
                Chunk chunk = rca.allocate(0);
                if (!chunk) {
                    fprintf(stderr, "no chunk\n");
                    exit(1);
                }
                rca.deallocate(chunk);
                workers[id].num_pairs.store(num_pairs, std::memory_order_relaxed);
            }
        });
    }
    auto count = [&] {
        uint64 sum = 0;
        for (const Worker& worker : workers) {
            sum += worker.num_pairs.load(std::memory_order_relaxed);
        }
        return sum;
    };
    std::this_thread::sleep_for(duration / 2); // warm-up
    const uint64 first = count();
    const auto start = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(duration);
    const uint64 last = count();
    const std::chrono::duration<double, std::nano> time = std::chrono::steady_clock::now() - start;
    stopped = true;
    for (std::thread& thread : threads) {
        thread.join();
    }
    printf("{\"ns\": %.1f}\n", time.count() * num_threads / (double)(last - first));
}
