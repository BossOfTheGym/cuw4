// The config file named by CUW4_CONFIG, as the program sees it.

#include <filesystem>
#include <string>

#include <gtest/gtest.h>

#include "common/api.hpp"
#include "common/fresh_process.hpp"
#include "common/threads.hpp"

using namespace cuw4;

namespace {
    // Runs the job with the variable set to the path.
    template<class Job>
    void expect_success_with(const std::string& path, Job&& job, const char* stderr_pattern) {
        expect_fresh_success("", [&] {
            setenv("CUW4_CONFIG", path.c_str(), 1);
            return job();
        }, stderr_pattern);
    }

    bool uses_defaults() {
        JOB_CHECK(cuw4_max_alloc_size() == 1 << 26 && cuw4_max_alignment() == 1 << 12 && cuw4_max_alloc_size_huge() == 0);
        Block block = Block::create(100000, 1);
        JOB_CHECK(block.destroy());
        cuw4_allocator_stats_t stats = allocator_stats();
        JOB_CHECK(stats.rca.num_regions == 6 && stats.rca.regions[0].total == 1 << 15 && stats.rca_huge.num_regions == 0);
        return true;
    }
}

TEST(ApiConfig, ConfigOfTheRepository) {
    std::string path = std::filesystem::path{__FILE__}.parent_path().parent_path() / "cuw4.conf";
    expect_success_with(path, uses_defaults, "^$");
}

TEST(ApiConfig, NoVariable) {
    expect_fresh_success("[rca]\nmax_chunk_size_log2 = 21\n", [] {
        unsetenv("CUW4_CONFIG");
        return uses_defaults();
    });
}

TEST(ApiConfig, NotAFile) {
    expect_success_with("/no/such/file", uses_defaults, "^cuw4: warning: options: defaults are used, cannot read /no/such/file, errno 2\n$");
    expect_success_with("/", uses_defaults, "^cuw4: warning: options: defaults are used, cannot read /, errno [0-9]+\n$");
    expect_success_with("", uses_defaults, "^cuw4: warning: options: defaults are used, cannot read , errno 2\n$");
}

// Everything that can be used is used, the rest is reported once.
TEST(ApiConfig, Broken) {
    constexpr const char* config =
        "stray = 1\n"
        "[allocator]\n"
        "max_alignment_log2 = 13\n"
        "max_threads = many\n"
        "[rca\n"
        "[rca]\n"
        "max_chunk_size_log2 = 22\n"
        "retain=on\n"
        "[rca_huge]\n"
        "enabled = on\n"
        "min_chunk_size_log2 = 50\n"
        "[unknown]\n"
        "key = 1";
    // every line of the output is a warning
    const char* pattern = "^(cuw4: warning: [^\n]+\n){6}$";
    expect_fresh_success(config, [] {
        run_threads(8, [](uint) {
            if (!cuw4_alloc(16, 1 << 13) || cuw4_max_alignment() != 1 << 13) {
                _exit(1);
            }
        });
        JOB_CHECK(cuw4_max_alloc_size() == 1 << 22 && cuw4_max_alloc_size_huge() == 0);
        return true;
    }, pattern);
}

TEST(ApiConfig, Garbage) {
    std::string text;
    uint32 value = 1;
    for (uint32 i = 0; i < 2000; i++) {
        value = value * 1103515245 + 12345;
        text += (char)(value >> 16);
    }
    expect_fresh_success(text, uses_defaults, "cuw4: warning: ");
}
