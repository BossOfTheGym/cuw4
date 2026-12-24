#pragma once

#include <latch>
#include <thread>
#include <vector>

#include "cuw4/base/typedefs.hpp"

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
