#pragma once

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <unistd.h>

// Tests of the public api need processes that have not used it yet: the config is read once and the allocator is never destroyed.
// The test starts its executable again and gets to the same statement there, so it must not use cuw4 before.

// The config is a file in memory, there is nothing to clean up.
inline void set_config(std::string_view text) {
    int fd = memfd_create("cuw4.conf", 0);
    if (fd < 0 || write(fd, text.data(), text.size()) != (ssize_t)text.size()) {
        std::abort();
    }
    setenv("CUW4_CONFIG", ("/proc/self/fd/" + std::to_string(fd)).c_str(), 1);
}

// If a test takes too much memory the system must kill it and not something else. Inherited by children.
inline void volunteer_for_oom_killer() {
    int fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (fd < 0 || write(fd, "1000", 4) != 4) {
        std::abort();
    }
    close(fd);
}

// Runs the job in a fresh process, it returns true on success. gtest macros do not work there. stderr must match the pattern.
template<class Job>
void expect_fresh_success(std::string_view config, Job&& job, const char* stderr_pattern = "^$") {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            volunteer_for_oom_killer();
            set_config(config);
            _exit(job() ? 0 : 1);
        },
        testing::ExitedWithCode(0), stderr_pattern
    );
}

// The job must abort.
template<class Job>
void expect_fresh_death(std::string_view config, Job&& job, const char* stderr_pattern) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            volunteer_for_oom_killer();
            set_config(config);
            job();
            _exit(0);
        },
        testing::KilledBySignal(SIGABRT), stderr_pattern
    );
}

// Tells which condition of a job has failed.
#define JOB_CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
            return false; \
        } \
    } while (0)
