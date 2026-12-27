// Allocates and frees one object of a fixed size again and again, nothing else. The object is not touched.
//
// The arguments are those of bench_speed, the scenario is the size, so cmp.py can run it:
//
//     g++ -std=c++20 -O2 -o build/fixed scripts/compare/fixed.cpp
//     build/fixed cuw4|tcmalloc <library> <size> 1 <milliseconds> [cpu]
//     scripts/compare/cmp.py -b build/fixed --counters -l a=a.so b=b.so tcmalloc=/usr/lib/libtcmalloc_minimal.so.4 -s 100:1:8 20000:1:8

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <dlfcn.h>
#include <sched.h>

namespace {
    constexpr uint64_t alignment = 16;
    constexpr uint64_t round_size = 100000;

    void* (*allocate)(uint64_t size, uint64_t alignment);
    void (*deallocate)(void* ptr, uint64_t size, uint64_t alignment);
    void* (*tc_malloc)(size_t size);
    void (*tc_free_sized)(void* ptr, size_t size);

    template<class Function>
    void load(void* library, const char* symbol, Function*& function) {
        function = library ? (Function*)dlsym(library, symbol) : nullptr;
        if (!function) {
            fprintf(stderr, "%s\n", dlerror());
            exit(1);
        }
    }

    double now_ns() {
        return (double)std::chrono::steady_clock::now().time_since_epoch().count();
    }

    // ns per pair
    template<class Pair>
    double measure(double duration_ns, Pair pair) {
        std::vector<double> rounds;
        const double begin = now_ns();
        for (double start = begin; start < begin + 1.5 * duration_ns;) {
            for (uint64_t i = 0; i < round_size; i++) {
                pair();
            }
            const double end = now_ns();
            // the first third is a warm-up
            if (start > begin + 0.5 * duration_ns) {
                rounds.push_back((end - start) / round_size);
            }
            start = end;
        }
        std::sort(rounds.begin(), rounds.end());
        return rounds.empty() ? 0 : rounds[rounds.size() / 2];
    }
}

int main(int argc, char** argv) {
    if (argc < 6 || strcmp(argv[4], "1") != 0) {
        fprintf(stderr, "usage: %s cuw4|tcmalloc <library> <size> 1 <milliseconds> [cpu]\n", argv[0]);
        return 2;
    }
    if (argc > 6) {
        cpu_set_t cpus;
        CPU_ZERO(&cpus);
        CPU_SET(atoi(argv[6]), &cpus);
        if (sched_setaffinity(0, sizeof(cpus), &cpus) != 0) {
            perror("sched_setaffinity");
            return 1;
        }
    }
    void* library = dlopen(argv[2], RTLD_NOW);
    const uint64_t size = strtoull(argv[3], nullptr, 10);
    const double duration_ns = atof(argv[5]) * 1e6;
    double ns;
    if (strcmp(argv[1], "tcmalloc") == 0) {
        load(library, "tc_malloc", tc_malloc);
        load(library, "tc_free_sized", tc_free_sized);
        ns = measure(duration_ns, [size] { tc_free_sized(tc_malloc(size), size); });
    } else {
        load(library, "cuw4_alloc", allocate);
        load(library, "cuw4_free", deallocate);
        ns = measure(duration_ns, [size] { deallocate(allocate(size, alignment), size, alignment); });
    }
    printf("{\"ns\": %.3f}\n", ns);
}
