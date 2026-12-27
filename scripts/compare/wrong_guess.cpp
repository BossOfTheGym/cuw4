// Peak of resident memory if some of the objects that are said to be short-lived are not.
//
// Everything is allocated as short-lived, 16 B - 1 KiB, every power of two is equally probable. Most of the objects are freed after 1000
// allocations on average, in random order. The given part of them lives 1000 times longer, after that they are freed in the order of their
// birth. The program makes 5 million allocations and writes to every cacheline of them, so the state is steady at the end. What the
// process had before the first allocation is subtracted.
//
//     g++ -std=c++20 -O2 -o build/wrong_guess scripts/compare/wrong_guess.cpp
//     build/wrong_guess cuw4|cuw4-short-term|tcmalloc <library> <long-lived objects per 1000 allocations>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <dlfcn.h>

namespace {
    constexpr uint64_t alignment = 16;
    constexpr uint64_t num_allocations = 5'000'000;
    constexpr uint64_t num_short_lived = 1000;
    constexpr uint64_t long_life = 1000 * num_short_lived;
    constexpr uint64_t num_samples = 200;

    void* (*allocate)(uint64_t size, uint64_t alignment);
    void (*deallocate)(void* ptr, uint64_t size, uint64_t alignment);
    void* (*tc_malloc)(size_t size);
    void (*tc_free_sized)(void* ptr, size_t size);

    struct Object {
        void* ptr{};
        uint64_t size{};
        uint64_t death{}; // index of the allocation, for long-lived ones
    };

    // splitmix64
    uint64_t random_number() {
        static uint64_t state = 1;
        uint64_t x = state += 0x9e3779b97f4a7c15;
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9;
        x = (x ^ (x >> 27)) * 0x94d049bb133111eb;
        return x ^ (x >> 31);
    }

    template<class Function>
    void load(void* library, const std::string& symbol, Function*& function) {
        function = library ? (Function*)dlsym(library, symbol.c_str()) : nullptr;
        if (!function) {
            fprintf(stderr, "%s\n", dlerror());
            exit(1);
        }
    }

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

    void create(Object& object) {
        object.size = (uint64_t)(16 * std::pow(64.0, (double)(random_number() >> 11) * 0x1p-53));
        object.ptr = tc_malloc ? tc_malloc(object.size) : allocate(object.size, alignment);
        if (!object.ptr) {
            fprintf(stderr, "no memory\n");
            exit(1);
        }
        for (uint64_t i = 0; i < object.size; i += 64) {
            ((char*)object.ptr)[i] = 1;
        }
    }

    void destroy(Object& object) {
        if (object.ptr) {
            tc_malloc ? tc_free_sized(object.ptr, object.size) : deallocate(object.ptr, object.size, alignment);
            object = {};
        }
    }
}

int main(int argc, char** argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: %s cuw4|cuw4-short-term|tcmalloc <library> <long-lived objects per 1000 allocations>\n", argv[0]);
        return 2;
    }
    void* library = dlopen(argv[2], RTLD_NOW);
    const std::string adapter = argv[1];
    if (adapter == "tcmalloc") {
        load(library, "tc_malloc", tc_malloc);
        load(library, "tc_free_sized", tc_free_sized);
    } else {
        load(library, adapter == "cuw4-short-term" ? "cuw4_alloc_short_term" : "cuw4_alloc", allocate);
        load(library, "cuw4_free", deallocate);
    }
    const uint64_t num_long_per_1000 = strtoull(argv[3], nullptr, 10);

    // their memory is touched before the measurement
    std::vector<Object> short_lived(num_short_lived);
    std::vector<Object> long_lived(long_life * (num_long_per_1000 + 1) / 1000 * 2, Object{nullptr, 1, 1});
    uint64_t begin = 0; // the oldest long-lived object
    uint64_t end = 0;
    uint64_t live = 0;
    uint64_t peak_live = 0;
    double peak = 0;
    const double baseline = resident_mib();
    for (uint64_t i = 0; i < num_allocations; i++) {
        while (begin != end && long_lived[begin % long_lived.size()].death == i) {
            Object& object = long_lived[begin++ % long_lived.size()];
            live -= object.size;
            destroy(object);
        }
        const bool lives_long = random_number() % 1000 < num_long_per_1000;
        if (lives_long && end - begin == long_lived.size()) {
            fprintf(stderr, "too many long-lived objects\n");
            return 1;
        }
        Object& object = lives_long ? long_lived[end++ % long_lived.size()] : short_lived[random_number() % num_short_lived];
        if (!lives_long) {
            live -= object.ptr ? object.size : 0;
            destroy(object);
        }
        create(object);
        object.death = i + long_life;
        live += object.size;
        peak_live = std::max(peak_live, live);
        if (i % (num_allocations / num_samples) == 0) {
            peak = std::max(peak, resident_mib() - baseline);
        }
    }
    printf("live %.1f MiB, peak %.1f MiB, at the end %.1f MiB\n", (double)peak_live / 0x1p20, peak, resident_mib() - baseline);
}
