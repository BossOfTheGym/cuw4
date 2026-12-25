// The config file named by the environment variable, as the program sees it.

#include <string>

#include <gtest/gtest.h>

#include "common/api.hpp"
#include "common/fresh_process.hpp"
#include "common/threads.hpp"
#include "cuw4/alloc/options.hpp"
#include "cuw4/base/bits.hpp"

using namespace cuw4;

namespace {
    // Runs the job with the variable set to the path.
    template<class Job>
    void expect_success_with(const std::string& path, Job&& job, const char* stderr_pattern) {
        expect_fresh_success("", [&] {
            setenv(conf_config_variable, path.c_str(), 1);
            return job();
        }, stderr_pattern);
    }

    uint64 max_huge_size(const AllocatorOptions& options) {
        return options.rca_huge.enabled ? intpow2(options.rca_huge.config.max_chunk_size_log2) : 0;
    }

    bool uses(const AllocatorOptions& options) {
        const RcaConfig& rca = options.rca;
        JOB_CHECK(cuw4_max_alloc_size() == intpow2(rca.max_chunk_size_log2));
        JOB_CHECK(cuw4_max_alignment() == intpow2(options.allocator.max_alignment_log2));
        JOB_CHECK(cuw4_max_alloc_size_huge() == max_huge_size(options));
        Block block = Block::create(100000, 1);
        JOB_CHECK(block.destroy());
        cuw4_allocator_stats_t stats = allocator_stats();
        JOB_CHECK(stats.rca.num_regions == rca.max_chunk_size_log2 - rca.min_chunk_size_log2 + 1);
        JOB_CHECK(stats.rca.regions[0].total == intpow2(rca.region_size_log2 - rca.min_chunk_size_log2));
        JOB_CHECK((stats.rca_huge.num_regions != 0) == options.rca_huge.enabled);
        return true;
    }

    // of the build
    bool uses_defaults() {
        return uses({});
    }

    bool uses_repository_config() {
        return uses(load_options(repository_config().c_str()));
    }
}

TEST(ApiConfig, ConfigOfTheRepository) {
    expect_success_with(repository_config(), uses_repository_config, "^$");
}

TEST(ApiConfig, NoVariable) {
    expect_fresh_success("[rca]\nmax_chunk_size_log2 = 21\n", [] {
        unsetenv(conf_config_variable);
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
        JOB_CHECK(cuw4_max_alloc_size() == 1 << 22 && cuw4_max_alloc_size_huge() == max_huge_size({}));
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
    expect_fresh_success(text, uses_repository_config, "cuw4: warning: ");
}
