#pragma once

// Utilities of the benchmark programs. Memory of the harness comes from mmap: it must not get into the heap of glibc, which is
// measured too.

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <type_traits>

#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

namespace bench {
    inline constexpr int exit_code_failed = 3;

    // The program prints one JSON object, this one tells why there is no result. Can be called by any thread.
    [[noreturn, gnu::cold, gnu::noinline, gnu::format(printf, 1, 2)]] inline void fail(const char* format, ...) {
        char message[512];
        va_list args;
        va_start(args, format);
        vsnprintf(message, sizeof(message), format, args);
        va_end(args);
        for (char& c : message) {
            c = c == '"' || c == '\\' ? '\'' : c;
        }
        printf("{\"failed\": \"%s\"}\n", message);
        fflush(stdout);
        _exit(exit_code_failed);
    }

    inline uint64_t now_ns() {
        timespec time;
        clock_gettime(CLOCK_MONOTONIC, &time);
        return (uint64_t)time.tv_sec * 1'000'000'000 + (uint64_t)time.tv_nsec;
    }

    // Zeroed array that is resident from the beginning and is never freed.
    template<class T>
    struct Array {
        static_assert(std::is_trivially_destructible_v<T>);

        static Array create(uint64_t size) {
            void* data = mmap(nullptr, size * sizeof(T), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
            if (data == MAP_FAILED) {
                fail("no memory for the harness");
            }
            return {(T*)data, size};
        }

        T& operator[](uint64_t i) const { return data[i]; }

        T* data{};
        uint64_t size{};
    };

    // Moves the calling thread to one cpu of a list like "0,1,2", threads take them by turns. Null means that threads are not pinned.
    inline void pin_thread(const char* cpus, uint32_t thread) {
        if (!cpus) {
            return;
        }
        uint32_t count = 1;
        for (const char* c = cpus; *c; c++) {
            count += *c == ',';
        }
        for (uint32_t i = thread % count; i > 0; cpus++) {
            i -= *cpus == ',';
        }
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(strtoul(cpus, nullptr, 10), &set);
        if (sched_setaffinity(0, sizeof(set), &set) != 0) {
            fail("cannot pin a thread to a cpu");
        }
    }

    inline uint64_t parse_number(const char* text) {
        char* end;
        uint64_t number = strtoull(text, &end, 10);
        if (end == text || *end) {
            fail("not a number: %s", text);
        }
        return number;
    }
}
