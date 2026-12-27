// The longest pause of a thread after another one has freed a lot of its memory at once.
//
// One thread allocates, another one frees everything in random order, then the first one goes on with short operations and takes the time
// of each. Every second round it calls cuw4_reclaim instead.
//
// If both threads have the same cpu, there is only one: it frees everything itself, and the time of these operations is taken.
//
//     g++ -O2 -o build/pause scripts/compare/pause.cpp
//     build/pause <library> <objects> <size, 0: 16 B - 1 KiB> <cpu of the owner> <cpu of the other thread> [rounds]

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <pthread.h>

using Clock = std::chrono::steady_clock;

namespace {
    struct Object {
        void* ptr;
        uint64_t size;
    };

    constexpr uint64_t alignment = 16;
    constexpr int num_operations = 200'000;
    // an operation that takes longer did a reclaim
    constexpr double min_pause_us = 3;

    void pin_thread(int cpu) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
    }

    double microseconds(Clock::duration duration) {
        return std::chrono::duration<double, std::micro>(duration).count();
    }

    double median(std::vector<double> values) {
        std::sort(values.begin(), values.end());
        return values[values.size() / 2];
    }
}

int main(int argc, char** argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: %s <library> <objects> <size, 0: mixed> <cpu> <cpu of the other thread> [rounds]\n", argv[0]);
        return 2;
    }
    void* library = dlopen(argv[1], RTLD_NOW);
    if (!library) {
        fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    auto* allocate = (void* (*)(uint64_t, uint64_t))dlsym(library, "cuw4_alloc");
    auto* deallocate = (void (*)(void*, uint64_t, uint64_t))dlsym(library, "cuw4_free");
    auto* reclaim = (void (*)())dlsym(library, "cuw4_reclaim");
    const uint64_t num_objects = strtoull(argv[2], nullptr, 10);
    const uint64_t size = strtoull(argv[3], nullptr, 10);
    const int cpu = atoi(argv[4]);
    const int other_cpu = atoi(argv[5]);
    const int num_rounds = argc > 6 ? atoi(argv[6]) : 5;

    pin_thread(cpu);
    std::mt19937_64 random{42};
    std::vector<double> longest, all_pauses, whole_reclaim;
    for (int round = 0; round < 2 * num_rounds; round++) {
        std::vector<Object> objects(num_objects);
        for (Object& object : objects) {
            const uint64_t power = uint64_t{16} << random() % 6;
            object.size = size ? size : power + random() % power;
            object.ptr = allocate(object.size, alignment);
            *(char*)object.ptr = 1;
        }
        std::shuffle(objects.begin(), objects.end(), random);
        double greatest = 0;
        double sum = 0;
        auto last = Clock::now();
        auto count_operation = [&] {
            auto now = Clock::now();
            const double time = microseconds(now - last);
            last = now;
            greatest = std::max(greatest, time);
            sum += time > min_pause_us ? time : 0;
        };
        if (cpu == other_cpu) {
            for (const Object& object : objects) {
                deallocate(object.ptr, object.size, alignment);
                count_operation();
            }
        } else {
            std::thread{[&] {
                pin_thread(other_cpu);
                for (const Object& object : objects) {
                    deallocate(object.ptr, object.size, alignment);
                }
            }}.join();
        }

        if (round % 2) {
            auto start = Clock::now();
            reclaim();
            whole_reclaim.push_back(microseconds(Clock::now() - start));
            continue;
        }
        last = Clock::now();
        for (int i = 0; i < num_operations; i++) {
            deallocate(allocate(100, alignment), 100, alignment);
            count_operation();
        }
        longest.push_back(greatest);
        all_pauses.push_back(sum);
        reclaim();
    }
    printf("longest pause %.0f us, all pauses %.0f us, cuw4_reclaim %.0f us, %.1f ns per object\n", median(longest), median(all_pauses),
        median(whole_reclaim), median(whole_reclaim) * 1000 / (double)num_objects);
}
