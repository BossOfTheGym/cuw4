// Measures how long it takes to allocate, write to and free an object. One process measures one scenario of one allocator.
//
// The time includes the loop itself and writing to the memory, both are the same for all allocators. Cache misses caused by the
// placement of objects are a part of the result.
//
// Every thread warms the heap up, at least with a given amount of work, and keeps working until the others are ready. Then all of them
// are measured at once: every thread takes its own time from the first complete round to the last one, so nobody works alone at the
// end.
//
// In FanOut the threads that free have nothing to do for a part of the time, so it is not the time of a round that counts. A thread
// measures only how long it allocates or frees, the result is the sum of the mean times of both.

#include <atomic>
#include <cstring>

#include <pthread.h>
#include <signal.h>
#include <sys/time.h>
#include <unistd.h>

#include "adapters.hpp"
#include "support.hpp"
#include "workload.hpp"

using namespace bench;

namespace {
    enum class Pattern {
        Lifo,      // allocate all, free in reverse order
        Fifo,      // allocate all, free in the same order
        Random,    // replace a random object by a new one
        Lifetimes, // the same, but a few objects are known to live long and are rarely replaced
        Pipe,      // one thread allocates, another one frees
        FanOut,    // one thread allocates, all the others free neighbouring objects at the same time
        Exchange,  // replace a random object of a set that is common for all threads
        Churn,     // threads that live for a short time and leave a half of their objects to the next one
    };

    struct Scenario {
        const char* name;
        const char* description;
        Pattern pattern;
        Memory memory;
        uint32_t live;  // objects of a thread that are alive at the same time
        uint32_t round; // objects between checks of the clock, a multiple of `live` for patterns that free everything
        bool threaded;  // is it interesting to run it in many threads
    };

    constexpr Memory large{.min_size = 1 << 20, .max_size = 16 << 20, .touch_stride = 4096};

    constexpr Memory aligned(Memory memory, uint32_t min_alignment_log2, uint32_t max_alignment_log2) {
        memory.min_alignment_log2 = min_alignment_log2;
        memory.max_alignment_log2 = max_alignment_log2;
        return memory;
    }

    constexpr Memory fully_written(Memory memory) {
        memory.touch_stride = 64;
        return memory;
    }

    // FanOut deals objects like cards. A hand is what a thread gets and frees at once, big enough to neglect the time of reading the clock.
    constexpr uint32_t num_hands = 16;
    constexpr uint32_t hand_size = 64;

    constexpr Scenario scenarios[] = {
        {"small-pair", "16 B - 1 KiB, free right after allocation", Pattern::Lifo, small, 1, 4096, false},
        {"small-lifo", "16 B - 1 KiB, 1024 objects, last allocated is freed first", Pattern::Lifo, small, 1024, 4096, false},
        {"small-fifo", "16 B - 1 KiB, 1024 objects, first allocated is freed first", Pattern::Fifo, small, 1024, 4096, false},
        // what a request to a server does with its memory
        {"small-request-100", "16 B - 1 KiB, 100 objects, first allocated is freed first", Pattern::Fifo, small, 100, 4000, false},
        {"small-request-1000", "16 B - 1 KiB, 1000 objects, first allocated is freed first", Pattern::Fifo, small, 1000, 4000, false},
        {"small-request-10000", "16 B - 1 KiB, 10000 objects, first allocated is freed first", Pattern::Fifo, small, 10'000, 10'000, false},
        {"small-random", "16 B - 1 KiB, 10000 objects, a random one is replaced", Pattern::Random, small, 10'000, 4096, true},
        {"small-random-big-heap", "16 B - 1 KiB, 200000 objects, a random one is replaced", Pattern::Random, small, 200'000, 4096, false},
        {"small-align64", "16 B - 1 KiB aligned to 64 B, 10000 objects, a random one is replaced", Pattern::Random, aligned(small, 6, 6),
            10'000, 4096, false},
        {"small-align-any", "16 B - 1 KiB aligned to 16 B - 4 KiB, 10000 objects, a random one is replaced", Pattern::Random,
            aligned(small, 4, 12), 10'000, 4096, false},
        // Without categories almost every chunk has a long-lived object: 250 KiB of them hold 100 MiB per thread in cuw4 and 270 in cuw3.
        // Their number is chosen so that 12 threads fit into 4 GiB.
        {"small-lifetimes", "16 B - 1 KiB, 63 of 64 allocations replace a random one of 1024 short-lived objects, the others a random one "
            "of 1024 long-lived objects", Pattern::Lifetimes, small, num_short_lived + 1024, 4096, true},
        {"tiny-random", "16 - 64 B, 10000 objects, a random one is replaced", Pattern::Random, tiny, 10'000, 4096, true},
        {"moderate-random", "1 - 16 KiB, 500 objects, a random one is replaced", Pattern::Random, moderate, 500, 4096, true},
        {"medium-lifo", "16 - 256 KiB, 64 objects, last allocated is freed first", Pattern::Lifo, medium, 64, 1024, false},
        {"medium-fifo", "16 - 256 KiB, 64 objects, first allocated is freed first", Pattern::Fifo, medium, 64, 1024, false},
        {"medium-random", "16 - 256 KiB, 256 objects, a random one is replaced", Pattern::Random, medium, 256, 1024, true},
        {"medium-random-written", "the same, but every cacheline is written", Pattern::Random, fully_written(medium), 256, 256, false},
        {"mixed-lifo", "16 B - 256 KiB, 1024 objects, last allocated is freed first", Pattern::Lifo, mixed, 1024, 4096, false},
        {"mixed-fifo", "16 B - 256 KiB, 1024 objects, first allocated is freed first", Pattern::Fifo, mixed, 1024, 4096, false},
        {"mixed-random", "16 B - 256 KiB, 2000 objects, a random one is replaced", Pattern::Random, mixed, 2000, 4096, true},
        {"large-random", "1 - 16 MiB, 8 objects, a random one is replaced", Pattern::Random, large, 8, 8, false},
        {"small-pipe", "16 B - 1 KiB, one thread of a pair allocates, another one frees", Pattern::Pipe, small, 1024, 4096, true},
        {"mixed-pipe", "16 B - 256 KiB, one thread of a pair allocates, another one frees", Pattern::Pipe, mixed, 1024, 4096, true},
        {"small-fan-out", "16 B - 1 KiB, one thread allocates, all the others free, neighbouring objects at the same time; the mean time "
            "to allocate an object plus the mean time to free it, without waiting for objects", Pattern::FanOut, small,
            num_hands * hand_size, 4096, true},
        {"small-exchange", "16 B - 1 KiB, 1000 objects per thread, any thread replaces any object", Pattern::Exchange, small, 1000, 4096,
            true},
        {"mixed-exchange", "16 B - 256 KiB, 1000 objects per thread, any thread replaces any object", Pattern::Exchange, mixed, 1000, 4096,
            true},
        {"thread-churn", "16 B - 1 KiB, threads that replace 512 objects, a half was allocated by the previous thread; includes "
            "creation of a thread", Pattern::Churn, small, 512, 512, true},
    };

    // Random replacement makes the heap fragmented, it takes many replacements of every object until the state is steady.
    constexpr uint32_t num_warmup_replacements = 16;

    // Bounded queue for one producer and one consumer.
    struct Pipe {
        static constexpr uint32_t capacity = 1024;

        // All `count` objects or nothing, the same for `try_pop`.
        bool try_push(const Object* source, uint32_t count) {
            uint64_t tail = std::atomic_ref{producer.position}.load(std::memory_order_relaxed);
            if (tail + count - producer.other > capacity) {
                producer.other = std::atomic_ref{consumer.position}.load(std::memory_order_acquire);
                if (tail + count - producer.other > capacity) {
                    return false;
                }
            }
            for (uint32_t i = 0; i < count; i++) {
                objects[(tail + i) % capacity] = source[i];
            }
            std::atomic_ref{producer.position}.store(tail + count, std::memory_order_release);
            return true;
        }

        bool try_pop(Object* target, uint32_t count) {
            uint64_t head = std::atomic_ref{consumer.position}.load(std::memory_order_relaxed);
            if (consumer.other - head < count) {
                consumer.other = std::atomic_ref{producer.position}.load(std::memory_order_acquire);
                if (consumer.other - head < count) {
                    return false;
                }
            }
            for (uint32_t i = 0; i < count; i++) {
                target[i] = objects[(head + i) % capacity];
            }
            std::atomic_ref{consumer.position}.store(head + count, std::memory_order_release);
            return true;
        }

        struct alignas(64) Side {
            uint64_t position; // atomic
            uint64_t other;    // last seen position of the other side
        };

        Side producer;
        Side consumer;
        std::atomic<bool> closed; // the producer is over
        alignas(64) Object objects[capacity];
    };

    enum class Phase : uint32_t { Warmup, Measurement, End };

    struct alignas(64) Worker {
        // prepared before the measurement
        uint32_t index;
        pthread_t thread; // the first worker is the main thread
        Array<Request> requests; // the sequence is repeated
        Array<uint32_t> targets; // indices of objects to replace
        uint64_t warmup_rounds;

        uint64_t position; // in the sequence
        Array<Object> objects;
        Pipe* pipe; // FanOut: the first thread has an array of pipes to all the others
        uint32_t next_pipe;

        // result, valid if the worker allocates. FanOut: valid for all, without the time of waiting
        uint64_t num_objects;
        uint64_t time;
    };

    const Scenario* scenario;
    Adapter adapter;
    const char* cpus;
    int64_t duration_ms;
    Array<Worker> workers;
    Array<Request> shared_requests; // of the objects that are exchanged
    Array<void*> shared_objects;    // atomic
    std::atomic<Phase> phase;
    std::atomic<uint32_t> num_warming_up;

    // of a thread that allocates
    uint32_t num_pipes() {
        return scenario->pattern == Pattern::Pipe ? 1 : (uint32_t)workers.size - 1;
    }

    bool allocates(const Worker& worker) {
        switch (scenario->pattern) {
            case Pattern::Pipe: return worker.index % 2 == 0;
            case Pattern::FanOut: return worker.index == 0;
            default: return true;
        }
    }

    Object create(Request request, Lifetime lifetime = Lifetime::Unknown) {
        return create_object(adapter, request, scenario->memory.touch_stride, lifetime);
    }

    void round_batches(Worker& worker, const Request* requests) {
        Object* objects = worker.objects.data;
        uint32_t live = scenario->live;
        for (uint32_t begin = 0; begin < scenario->round; begin += live) {
            for (uint32_t i = 0; i < live; i++) {
                objects[i] = create(requests[begin + i]);
            }
            if (scenario->pattern == Pattern::Lifo) {
                for (uint32_t i = live; i > 0; i--) {
                    destroy_object(adapter, objects[i - 1]);
                }
            } else {
                for (uint32_t i = 0; i < live; i++) {
                    destroy_object(adapter, objects[i]);
                }
            }
        }
    }

    void round_random(Worker& worker, const Request* requests, const uint32_t* targets) {
        for (uint32_t i = 0; i < scenario->round; i++) {
            Object& object = worker.objects[targets[i]];
            if (object.ptr) {
                destroy_object(adapter, object);
            }
            object = create(requests[i]);
        }
    }

    void round_lifetimes(Worker& worker, const Request* requests, const uint32_t* targets) {
        for (uint32_t i = 0; i < scenario->round; i++) {
            Object& object = worker.objects[targets[i]];
            if (object.ptr) {
                destroy_object(adapter, object);
            }
            object = create(requests[i], i % long_period == 0 ? Lifetime::Long : Lifetime::Short);
        }
    }

    void round_produce(Worker& worker, const Request* requests) {
        for (uint32_t i = 0; i < scenario->round; i++) {
            Object object = create(requests[i]);
            while (!worker.pipe->try_push(&object, 1)) {
                __builtin_ia32_pause();
            }
        }
    }

    void round_consume(Worker& worker) {
        for (uint32_t i = 0; i < scenario->round; i++) {
            Object object;
            if (!worker.pipe->try_pop(&object, 1)) {
                __builtin_ia32_pause();
                return;
            }
            destroy_object(adapter, object);
        }
    }

    // Neighbouring objects go to different hands. Threads take turns, the one that does not keep up is skipped.
    void round_deal(Worker& worker, const Request* requests) {
        Object* objects = worker.objects.data;
        for (uint32_t begin = 0; begin < scenario->round; begin += num_hands * hand_size) {
            uint64_t start = now_ns();
            for (uint32_t i = 0; i < num_hands * hand_size; i++) {
                objects[i % num_hands * hand_size + i / num_hands] = create(requests[begin + i]);
            }
            worker.time += now_ns() - start;
            worker.num_objects += num_hands * hand_size;

            for (uint32_t hand = 0; hand < num_hands;) {
                if (worker.pipe[worker.next_pipe].try_push(&objects[hand * hand_size], hand_size)) {
                    hand++;
                } else {
                    __builtin_ia32_pause();
                }
                worker.next_pipe = (worker.next_pipe + 1) % num_pipes();
            }
        }
    }

    void round_free_hand(Worker& worker) {
        Object objects[hand_size];
        if (!worker.pipe->try_pop(objects, hand_size)) {
            __builtin_ia32_pause();
            return;
        }
        uint64_t start = now_ns();
        for (const Object& object : objects) {
            destroy_object(adapter, object);
        }
        worker.time += now_ns() - start;
        worker.num_objects += hand_size;
    }

    void round_exchange(const uint32_t* targets) {
        for (uint32_t i = 0; i < scenario->round; i++) {
            Request request = shared_requests[targets[i]];
            Object object = create(request);
            void* old = std::atomic_ref{shared_objects[targets[i]]}.exchange(object.ptr, std::memory_order_acq_rel);
            if (old) {
                destroy_object(adapter, {old, request});
            }
        }
    }

    // One round is the life of one thread.
    void round_churn(Worker& worker) {
        auto live = [](void* arg) -> void* {
            Worker& worker = *(Worker*)arg;
            const Request* requests = &worker.requests[worker.position];
            for (uint32_t i = 0; i < scenario->live; i++) {
                Object& object = worker.objects[i];
                if (i % 2 == 0 && object.ptr) {
                    destroy_object(adapter, object);
                }
                object = create(requests[i]);
            }
            for (uint32_t i = 1; i < scenario->live; i += 2) {
                destroy_object(adapter, worker.objects[i]);
            }
            return nullptr;
        };
        pthread_t thread;
        if (pthread_create(&thread, nullptr, live, &worker) != 0) {
            fail("cannot create a thread");
        }
        pthread_join(thread, nullptr);
    }

    void run_round(Worker& worker) {
        const Request* requests = &worker.requests[worker.position];
        const uint32_t* targets = &worker.targets[worker.position];
        switch (scenario->pattern) {
            case Pattern::Lifo:
            case Pattern::Fifo: round_batches(worker, requests); break;
            case Pattern::Random: round_random(worker, requests, targets); break;
            case Pattern::Lifetimes: round_lifetimes(worker, requests, targets); break;
            case Pattern::Pipe: allocates(worker) ? round_produce(worker, requests) : round_consume(worker); break;
            case Pattern::FanOut: allocates(worker) ? round_deal(worker, requests) : round_free_hand(worker); break;
            case Pattern::Exchange: round_exchange(targets); break;
            case Pattern::Churn: round_churn(worker); break;
        }
        worker.position = (worker.position + scenario->round) % worker.requests.size;
    }

    // A signal instead of a thread that sleeps: a program with one thread stays single-threaded, some allocators make use of it.
    void start_measurement() {
        signal(SIGALRM, [](int) { phase.store(Phase::End, std::memory_order_relaxed); });
        phase = Phase::Measurement;
        itimerval timer{.it_interval = {}, .it_value = {duration_ms / 1000, duration_ms % 1000 * 1000}};
        setitimer(ITIMER_REAL, &timer, nullptr);
    }

    void* run_worker(void* arg) {
        Worker& worker = *(Worker*)arg;
        pin_thread(cpus, worker.index);

        uint64_t warmup_end = now_ns() + (uint64_t)duration_ms * 1'000'000 / 2;
        for (uint64_t i = 0; i < worker.warmup_rounds || now_ns() < warmup_end; i++) {
            run_round(worker);
        }
        if (num_warming_up.fetch_sub(1) == 1) {
            start_measurement();
        }
        while (phase.load(std::memory_order_relaxed) == Phase::Warmup) {
            run_round(worker);
        }

        uint64_t num_rounds = 0;
        worker.num_objects = 0;
        worker.time = 0;
        uint64_t start = now_ns();
        while (phase.load(std::memory_order_relaxed) == Phase::Measurement) {
            run_round(worker);
            num_rounds++;
        }
        if (scenario->pattern != Pattern::FanOut) {
            worker.time = now_ns() - start;
            worker.num_objects = num_rounds * scenario->round;
        }

        if (scenario->pattern == Pattern::Pipe || scenario->pattern == Pattern::FanOut) {
            for (uint32_t i = 0; allocates(worker) && i < num_pipes(); i++) {
                worker.pipe[i].closed = true;
            }
            // the producer may be waiting for a free place
            while (!worker.pipe->closed) {
                run_round(worker);
            }
        }
        return nullptr;
    }

    // Allocations until every object has been replaced many times.
    uint64_t min_warmup() {
        switch (scenario->pattern) {
            case Pattern::Random:
            case Pattern::Exchange: return (uint64_t)scenario->live * num_warmup_replacements;
            case Pattern::Lifetimes: return (uint64_t)(scenario->live - num_short_lived) * long_period * num_warmup_replacements;
            default: return 0;
        }
    }

    // Index of the object that is replaced by the i-th allocation of the sequence.
    uint32_t random_target(uint64_t i, Random& random) {
        if (scenario->pattern == Pattern::Lifetimes) {
            // short-lived objects go first
            return i % long_period == 0 ? num_short_lived + (uint32_t)random.below(scenario->live - num_short_lived)
                                        : (uint32_t)random.below(num_short_lived);
        }
        return (uint32_t)random.below(scenario->pattern == Pattern::Exchange ? shared_objects.size : scenario->live);
    }

    void prepare_worker(uint32_t index) {
        Worker& worker = workers[index];
        worker.index = index;
        worker.warmup_rounds = min_warmup() / scenario->round + 4;

        // the sequence is longer than the warm-up: every object has to be replaced
        uint64_t length = std::max<uint64_t>(worker.warmup_rounds, 64) * scenario->round;
        worker.requests = Array<Request>::create(length);
        worker.targets = Array<uint32_t>::create(length);
        worker.objects = Array<Object>::create(scenario->live);

        Random random{index + 1};
        for (uint64_t i = 0; i < length; i++) {
            worker.requests[i] = random_request(scenario->memory, random);
            worker.targets[i] = random_target(i, random);
        }
        if (scenario->pattern == Pattern::Pipe || scenario->pattern == Pattern::FanOut) {
            uint32_t producer = scenario->pattern == Pattern::Pipe ? index & ~1u : 0;
            worker.pipe = allocates(worker) ? Array<Pipe>::create(num_pipes()).data : &workers[producer].pipe[index - producer - 1];
        }
    }

    void prepare(uint32_t num_threads) {
        workers = Array<Worker>::create(num_threads);
        shared_requests = Array<Request>::create((uint64_t)num_threads * scenario->live);
        shared_objects = Array<void*>::create(shared_requests.size);
        Random random{0};
        for (uint64_t i = 0; i < shared_requests.size; i++) {
            shared_requests[i] = random_request(scenario->memory, random);
        }
        for (uint32_t i = 0; i < num_threads; i++) {
            prepare_worker(i);
        }
    }

    // Nanoseconds that a thread spends on one object.
    double measure() {
        num_warming_up = (uint32_t)workers.size;
        for (uint64_t i = 1; i < workers.size; i++) {
            if (pthread_create(&workers[i].thread, nullptr, run_worker, &workers[i]) != 0) {
                fail("cannot create a thread");
            }
        }
        run_worker(&workers[0]);

        double objects_per_ns = 0;
        uint32_t num_allocating = 0;
        double free_time = 0; // FanOut
        double num_freed = 0;
        for (uint64_t i = 0; i < workers.size; i++) {
            Worker& worker = workers[i];
            if (i > 0) {
                pthread_join(worker.thread, nullptr);
            }
            if (allocates(worker)) {
                objects_per_ns += (double)worker.num_objects / (double)worker.time;
                num_allocating++;
            } else if (scenario->pattern == Pattern::FanOut) {
                free_time += (double)worker.time;
                num_freed += (double)worker.num_objects;
            }
        }
        return num_allocating / objects_per_ns + (num_freed ? free_time / num_freed : 0);
    }

    void print_scenarios() {
        const char* separator = "[";
        for (const Scenario& s : scenarios) {
            bool pairs = s.pattern == Pattern::Pipe || s.pattern == Pattern::FanOut || s.pattern == Pattern::Exchange;
            printf("%s{\"name\": \"%s\", \"description\": \"%s\", \"min_threads\": %d, \"threaded\": %s, \"lifetimes\": %s}", separator,
                s.name, s.description, pairs ? 2 : 1, s.threaded ? "true" : "false", s.pattern == Pattern::Lifetimes ? "true" : "false");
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
    if (argc < 6) {
        fprintf(stderr, "usage: %s list\n       %s <allocator> <library> <scenario> <threads> <milliseconds> [cpu,cpu,...]\n",
            argv[0], argv[0]);
        return 2;
    }
    for (const Scenario& s : scenarios) {
        scenario = strcmp(s.name, argv[3]) == 0 ? &s : scenario;
    }
    uint32_t num_threads = (uint32_t)parse_number(argv[4]);
    if (!scenario || !num_threads || (scenario->pattern == Pattern::Pipe && num_threads % 2)
        || (scenario->pattern == Pattern::FanOut && num_threads < 2)) {
        fail("unknown scenario or wrong number of threads");
    }
    cpus = argc > 6 ? argv[6] : nullptr;
    duration_ms = std::max<int64_t>((int64_t)parse_number(argv[5]), 1);
    prepare(num_threads);
    adapter = load_adapter(argv[1], argv[2]);
    printf("{\"version\": \"%s\", \"ns\": %.3f}\n", adapter.version, measure());
    fflush(stdout);
    // destructors of the libraries are not measured
    _exit(0);
}
