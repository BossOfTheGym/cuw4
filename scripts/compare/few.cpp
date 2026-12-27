// Resident memory of a program that has a few objects of every size: what it costs that every size in use takes a segment.
//
// Every thread allocates the same number of objects of every size of pools up to the limit, 32, 64, 96, 128, ..., and writes to every
// cacheline of them. What the program had before the first allocation is subtracted.
//
//     g++ -O2 -o build/few scripts/compare/few.cpp
//     build/few <library, - for malloc> <greatest size> <objects of every size> <threads> [no-thp]
//     no-thp   without transparent huge pages, whatever the system does by default

#include <barrier>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <sys/prctl.h>

namespace {
    constexpr uint64_t alignment = 16;

    double resident_mib() {
        FILE* file = fopen("/proc/self/smaps_rollup", "r");
        char line[256];
        double kib = 0;
        while (file && fgets(line, sizeof(line), file)) {
            if (strncmp(line, "Rss:", 4) == 0) {
                kib = strtod(line + 4, nullptr);
            }
        }
        if (file) {
            fclose(file);
        }
        return kib / 1024;
    }
}

int main(int argc, char** argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: %s <library, - for malloc> <greatest size> <objects of every size> <threads> [no-thp]\n", argv[0]);
        return 2;
    }
    if (argc > 5 && prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0) != 0) {
        perror("prctl");
        return 1;
    }
    auto* allocate = +[](uint64_t size, uint64_t) { return malloc(size); };
    if (strcmp(argv[1], "-") != 0) {
        void* library = dlopen(argv[1], RTLD_NOW);
        if (!library) {
            fprintf(stderr, "%s\n", dlerror());
            return 1;
        }
        allocate = (void* (*)(uint64_t, uint64_t))dlsym(library, "cuw4_alloc");
    }
    const uint64_t max_size = strtoull(argv[2], nullptr, 10);
    const uint64_t num_objects = strtoull(argv[3], nullptr, 10);
    const int num_threads = atoi(argv[4]);

    std::vector<uint64_t> sizes;
    uint64_t live = 0;
    for (uint64_t power = 32; power <= max_size; power *= 2) {
        sizes.push_back(power);
        // there is no pool of 48 bytes
        if (power >= 64 && power + power / 2 <= max_size) {
            sizes.push_back(power + power / 2);
        }
    }
    for (uint64_t size : sizes) {
        live += size * num_objects * num_threads;
    }

    std::barrier barrier(num_threads + 1);
    std::vector<std::thread> threads;
    for (int i = 0; i < num_threads; i++) {
        threads.emplace_back([&] {
            barrier.arrive_and_wait(); // stacks are resident
            barrier.arrive_and_wait();
            for (uint64_t n = 0; n < num_objects; n++) {
                for (uint64_t size : sizes) {
                    auto* object = (volatile char*)allocate(size, alignment);
                    if (!object) {
                        abort();
                    }
                    for (uint64_t offset = 0; offset < size; offset += 64) {
                        object[offset] = 1;
                    }
                }
            }
            barrier.arrive_and_wait();
            barrier.arrive_and_wait();
        });
    }
    barrier.arrive_and_wait();
    const double before = resident_mib();
    barrier.arrive_and_wait();
    barrier.arrive_and_wait();
    printf("%.1f MiB resident for %.1f MiB of objects\n", resident_mib() - before, (double)live / (1 << 20));
    barrier.arrive_and_wait();
    for (std::thread& thread : threads) {
        thread.join();
    }
}
