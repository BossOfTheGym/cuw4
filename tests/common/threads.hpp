#pragma once

#include <chrono>
#include <latch>
#include <thread>
#include <vector>

#include "cuw4/base/typedefs.hpp"

// Limits the time of a loop that waits for other threads: something that is lost must be a failure of the test, not a hang.
struct TimeLimit {
    // Gives way to other threads. Returns false if the time is over.
    bool wait() const {
        std::this_thread::yield();
        return std::chrono::steady_clock::now() < deadline;
    }

    // no wait in tests takes that long, even with sanitizers
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds{60};
};

// Runs job(thread_index) in the given number of threads, all of them start at the same time. Returns when all of them are done.
template<class Job>
void run_threads(cuw4::uint num_threads, Job&& job) {
    std::latch start{num_threads};
    std::vector<std::jthread> threads;
    for (cuw4::uint i = 0; i < num_threads; i++) {
        threads.emplace_back([&start, &job, i] {
            start.arrive_and_wait();
            job(i);
        });
    }
}
