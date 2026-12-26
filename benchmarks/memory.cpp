// Measures how much memory an allocator takes from the system. One process measures one scenario of one allocator.
//
// Resident memory is `Rss` of /proc/self/smaps_rollup: the kernel walks over the page tables, so the value is exact. What the process had
// before the first allocation is subtracted: code, stacks and data of the harness, which are resident from the beginning.
// Samples are taken when no thread is working, many times per scenario. The peak is the greatest sample.
//
// Every scenario ends with some live objects. The final memory is measured, then unused memory is given back by the functions of the
// allocator that exist for this purpose, then it is measured again. The same is repeated after all objects have been freed.

#include <atomic>
#include <barrier>
#include <cstring>
#include <utility>

#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

#include "adapters.hpp"
#include "support.hpp"
#include "workload.hpp"

using namespace bench;

namespace {
    constexpr uint32_t num_samples = 100;

    Adapter adapter;
    uint64_t target_live; // bytes that a scenario keeps alive, more or less
    uint64_t seed;        // zero gives the sequences of the published results

    uint64_t max_rss;
    uint64_t baseline_rss;
    std::atomic<uint64_t> live;
    uint64_t peak_live;
    uint64_t peak_rss;

    // objects that are alive at the end of the scenario
    Array<Object> objects;

    // An independent sequence for every index.
    Random random_sequence(uint64_t index) {
        return {seed << 32 | index};
    }

    uint64_t resident_memory() {
        char text[4096];
        int fd = open("/proc/self/smaps_rollup", O_RDONLY);
        ssize_t size = fd < 0 ? -1 : read(fd, text, sizeof(text) - 1);
        close(fd);
        text[std::max<ssize_t>(size, 0)] = 0;
        const char* rss = strstr(text, "\nRss:");
        if (!rss) {
            fail("cannot read /proc/self/smaps_rollup");
        }
        return strtoull(rss + strlen("\nRss:"), nullptr, 10) * 1024;
    }

    uint64_t heap_rss() {
        uint64_t rss = resident_memory();
        return rss > baseline_rss ? rss - baseline_rss : 0;
    }

    // Other threads must be idle.
    void sample() {
        peak_live = std::max(peak_live, live.load(std::memory_order_relaxed));
        peak_rss = std::max(peak_rss, heap_rss());
        // do not bring the machine down
        if (peak_rss > max_rss) {
            fail("%lu MiB of resident memory for %lu MiB of objects, it is a half of the machine", peak_rss >> 20, peak_live >> 20);
        }
    }

    void create(Object& object, const Memory& memory, Random& random, Lifetime lifetime = Lifetime::Unknown) {
        object = create_object(adapter, random_request(memory, random), memory.touch_stride, lifetime);
        live.fetch_add(object.request.size, std::memory_order_relaxed);
    }

    void destroy(Object& object) {
        if (object.ptr) {
            destroy_object(adapter, object);
            live.fetch_sub(object.request.size, std::memory_order_relaxed);
            object = {};
        }
    }

    void replace(Object& object, const Memory& memory, Random& random, Lifetime lifetime = Lifetime::Unknown) {
        destroy(object);
        create(object, memory, random, lifetime);
    }

    // Threads that live until the end of the program and work only when they are told to.
    struct Team {
        static constexpr uint32_t max_threads = 64;
        using Task = void (*)(uint32_t thread);

        void start(uint32_t num_threads) {
            size = num_threads;
            barrier = new (barrier_memory) std::barrier<>(num_threads + 1);
            for (uint64_t i = 0; i < num_threads; i++) {
                pthread_t thread;
                if (pthread_create(&thread, nullptr, live, (void*)i) != 0) {
                    fail("cannot create a thread");
                }
            }
        }

        void run(Task new_task) {
            task = new_task;
            barrier->arrive_and_wait();
            barrier->arrive_and_wait();
        }

        static void* live(void* index);

        uint32_t size;
        Task task;
        std::barrier<>* barrier;
        alignas(std::barrier<>) char barrier_memory[sizeof(std::barrier<>)];
    };

    Team team;

    void* Team::live(void* index) {
        while (true) {
            team.barrier->arrive_and_wait();
            team.task((uint32_t)(uintptr_t)index);
            team.barrier->arrive_and_wait();
        }
    }

    // The live size is constant, objects are replaced at random: this is what fragmentation comes from.
    void run_replacement(const Memory& memory) {
        constexpr uint32_t num_replacements = 20;
        Random random = random_sequence(1);
        for (uint64_t i = 0; i < objects.size; i++) {
            create(objects[i], memory, random);
        }
        uint64_t period = objects.size * num_replacements / num_samples;
        for (uint32_t i = 0; i < num_samples; i++) {
            sample();
            for (uint64_t k = 0; k < period; k++) {
                replace(objects[random.below(objects.size)], memory, random);
            }
        }
    }

    // Most of the objects die at once in random order, the program goes on with the rest. Shows if its new objects gather in a part of the
    // memory or keep all of it in use.
    void run_shrink() {
        constexpr uint32_t num_replacements = 20;
        Random random = random_sequence(1);
        for (uint64_t i = 0; i < objects.size; i++) {
            create(objects[i], small, random);
        }
        sample();
        uint64_t num_left = 0;
        for (uint64_t i = 0; i < objects.size; i++) {
            if (random.below(10) == 0) {
                std::swap(objects[num_left++], objects[i]);
            } else {
                destroy(objects[i]);
            }
        }
        uint64_t period = num_left * num_replacements / num_samples;
        for (uint32_t i = 0; i < num_samples; i++) {
            sample();
            for (uint64_t k = 0; k < period; k++) {
                replace(objects[random.below(num_left)], small, random);
            }
        }
    }

    // The program grows, frees most of its memory in random order and grows again with other sizes.
    void run_waves() {
        constexpr uint32_t num_waves = 6;
        Random random = random_sequence(1);
        for (uint32_t wave = 0; wave < num_waves; wave++) {
            const Memory& memory = wave % 2 == 0 ? small : medium;
            uint64_t period = objects.size / (num_samples / num_waves / 2);
            for (uint64_t i = 0; i < objects.size && live < target_live; i++) {
                if (!objects[i].ptr) {
                    create(objects[i], memory, random);
                }
                if (i % (memory.min_size == small.min_size ? period : 64) == 0) {
                    sample();
                }
            }
            sample();
            for (uint64_t i = 0; i < objects.size; i++) {
                if (random.below(10) != 0) {
                    destroy(objects[i]);
                }
            }
            sample();
        }
    }

    // One object of `long_period` lives for a very long time, others are freed soon. The size of the live set is reached at the end.
    void run_lifetimes() {
        static Object short_lived[num_short_lived];
        Random random = random_sequence(1);
        uint64_t period = objects.size / num_samples + 1;
        for (uint64_t i = 0; i < objects.size; i++) {
            for (uint32_t k = 1; k < long_period; k++) {
                replace(short_lived[random.below(num_short_lived)], small, random, Lifetime::Short);
            }
            create(objects[i], small, random, Lifetime::Long);
            if (i % period == 0) {
                sample();
            }
        }
        for (Object& object : short_lived) {
            destroy(object);
        }
    }

    // Threads work with a different part of the objects every round: everything that is freed was allocated by somebody else.
    uint32_t remote_free_round;

    void run_remote_free() {
        for (remote_free_round = 0; remote_free_round < num_samples; remote_free_round++) {
            team.run([](uint32_t thread) {
                uint64_t part = objects.size / team.size;
                Object* own = &objects[part * ((thread + remote_free_round) % team.size)];
                Random random = random_sequence((uint64_t)remote_free_round * Team::max_threads + thread);
                for (uint64_t i = 0; i < part; i++) {
                    if (!own[i].ptr || random.below(2) == 0) {
                        replace(own[i], small, random);
                    }
                }
            });
            sample();
        }
    }

    // Every thread replaces its objects several times and dies. What is left is freed by a new thread four generations later.
    void run_generations() {
        constexpr uint32_t num_threads = 8;
        constexpr uint32_t num_live_generations = 4;
        constexpr uint32_t num_replacements = 10;
        constexpr uint32_t num_generations = 50;
        struct Arg {
            uint32_t thread;
            uint32_t generation;
        };
        static Arg args[num_threads];

        for (uint32_t generation = 0; generation < num_generations; generation++) {
            pthread_t threads[num_threads];
            for (uint32_t i = 0; i < num_threads; i++) {
                args[i] = {i, generation};
                auto live = [](void* arg) -> void* {
                    auto [thread, generation] = *(Arg*)arg;
                    uint64_t part = objects.size / (num_threads * num_live_generations);
                    Object* own = &objects[part * (generation % num_live_generations * num_threads + thread)];
                    Random random = random_sequence((uint64_t)generation * num_threads + thread);
                    for (uint32_t k = 0; k < num_replacements; k++) {
                        for (uint64_t i = 0; i < part; i++) {
                            replace(own[i], small, random);
                        }
                    }
                    return nullptr;
                };
                if (pthread_create(&threads[i], nullptr, live, &args[i]) != 0) {
                    fail("cannot create a thread");
                }
            }
            for (pthread_t thread : threads) {
                pthread_join(thread, nullptr);
            }
            sample();
        }
    }

    struct Scenario {
        const char* name;
        const char* description;
        void (*run)();
        double mean_size;
        uint32_t team_size{};
        bool lifetimes{}; // are they known
    };

    const Scenario scenarios[] = {
        {"small-replacement", "constant number of objects of 16 B - 1 KiB, random ones are replaced, 20 times each on average",
            [] { run_replacement(small); }, small.mean_size()},
        {"tiny-replacement", "constant number of objects of 16 - 64 B, random ones are replaced, 20 times each on average",
            [] { run_replacement(tiny); }, tiny.mean_size()},
        {"moderate-replacement", "constant number of objects of 1 - 16 KiB, random ones are replaced, 20 times each on average",
            [] { run_replacement(moderate); }, moderate.mean_size()},
        {"mixed-replacement", "constant number of objects of 16 B - 256 KiB, random ones are replaced, 20 times each on average",
            [] { run_replacement(mixed); }, mixed.mean_size()},
        {"shrink", "grows with objects of 16 B - 1 KiB, frees random 90 %, replaces random ones of the rest, 20 times each on average",
            run_shrink, small.mean_size()},
        {"waves", "grows with objects of 16 B - 1 KiB, frees random 90 %, grows with objects of 16 - 256 KiB, frees random 90 %, 3 times",
            run_waves, small.mean_size()},
        {"lifetimes", "objects of 16 B - 1 KiB, 63 of 64 are freed soon, the others are never freed", run_lifetimes,
            small.mean_size(), 0, true},
        {"remote-free", "4 threads replace objects of 16 B - 1 KiB allocated by each other", run_remote_free, small.mean_size(), 4},
        {"dead-threads", "50 generations of 8 threads, objects of 16 B - 1 KiB are freed by threads of later generations", run_generations,
            small.mean_size()},
    };

    void trim() {
        if (team.size) {
            team.run([](uint32_t) { adapter.trim_thread(); });
        }
        adapter.trim_thread();
        adapter.trim_process();
        adapter.trim_thread();
    }

    void measure(const Scenario& scenario) {
        if (scenario.team_size) {
            team.start(scenario.team_size);
        }
        max_rss = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE) / 2;
        baseline_rss = resident_memory();
        scenario.run();
        sample();
        uint64_t final_live = live;
        uint64_t final_rss = heap_rss();
        trim();
        uint64_t final_trimmed = heap_rss();
        for (uint64_t i = 0; i < objects.size; i++) {
            destroy(objects[i]);
        }
        uint64_t empty_rss = heap_rss();
        trim();
        uint64_t empty_trimmed = heap_rss();
        printf("{\"version\": \"%s\", \"peak_live\": %lu, \"peak_rss\": %lu, \"final_live\": %lu, \"final_rss\": %lu, "
            "\"final_trimmed\": %lu, \"empty_rss\": %lu, \"empty_trimmed\": %lu}\n",
            adapter.version, peak_live, peak_rss, final_live, final_rss, final_trimmed, empty_rss, empty_trimmed);
    }

    void print_scenarios() {
        const char* separator = "[";
        for (const Scenario& s : scenarios) {
            printf("%s{\"name\": \"%s\", \"description\": \"%s\", \"lifetimes\": %s}", separator, s.name, s.description,
                s.lifetimes ? "true" : "false");
            separator = ",\n";
        }
        printf("]\n");
    }
}

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "list") == 0) {
        print_scenarios();
        return 0;
    }
    if (argc != 5 && argc != 6) {
        fprintf(stderr, "usage: %s list\n       %s <allocator> <library> <scenario> <live MiB> [seed]\n", argv[0], argv[0]);
        return 2;
    }
    const Scenario* scenario = nullptr;
    for (const Scenario& s : scenarios) {
        scenario = strcmp(s.name, argv[3]) == 0 ? &s : scenario;
    }
    if (!scenario) {
        fail("unknown scenario");
    }
    target_live = parse_number(argv[4]) << 20;
    seed = argc > 5 ? parse_number(argv[5]) : 0;
    objects = Array<Object>::create((uint64_t)((double)target_live / scenario->mean_size));
    adapter = load_adapter(argv[1], argv[2]);
    measure(*scenario);
    fflush(stdout);
    _exit(0);
}
