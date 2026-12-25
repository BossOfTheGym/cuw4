// Nothing in the public interface may call malloc, free and the like, neither directly nor through libc.

#include <cstdio>
#include <ostream>

#include <gtest/gtest.h>
#include <pthread.h>

#include "common/api.hpp"
#include "common/fresh_process.hpp"
#include "common/malloc_counter.hpp"
#include "common/processes.hpp"

using namespace cuw4;

namespace {
    constexpr const char* full_config =
        "[allocator]\n"
        "heap_sharing = shared\n"
        "[reclaim]\n"
        "retired_period = 3\n"
        "dead_period = 5\n"
        "[rca_huge]\n"
        "enabled = on\n"
        "page_size_log2 = 21\n"
        "[diagnostics]\n"
        "alloc_shadow = on\n"
        "chunk_shadow = on\n";

    // falls back to default values
    constexpr const char* broken_config =
        "[allocator\n"
        "[allocator]\n"
        "heap_sharing = maybe\n"
        "max_threads = 99999999999999999999999\n"
        "no_such_key = 1\n"
        "garbage\n"
        "[rca]\n"
        "max_chunk_size_log2 = 99\n";

    constexpr uint32 num_sizes = 8;

    // Calls every function, nothing here allocates except for what is tested.
    void use_everything() {
        for (auto alloc : {cuw4_alloc, cuw4_alloc_short_term, cuw4_alloc_long_term, cuw4_alloc_huge}) {
            void* ptrs[num_sizes];
            for (uint32 i = 0; i < num_sizes; i++) {
                ptrs[i] = alloc(uint64{16} << 3 * i, 16 << i);
            }
            for (uint32 i = 0; i < num_sizes; i++) {
                cuw4_free(ptrs[i], uint64{16} << 3 * i, 16 << i);
            }
        }
        cuw4_free_handle(cuw4_alloc_handle(1000, 64));
        for (uint32 count : {10, 1000}) {
            auto* batch = (char*)cuw4_alloc_batch(count, 100, 256);
            for (uint32 i = 0; batch && i < count; i++) {
                cuw4_free(batch + i * 256, 100, 256);
            }
        }
        (void)cuw4_alloc(cuw4_max_alloc_size() + 1, cuw4_max_alignment());
        (void)cuw4_max_alloc_size_huge();
        uint64_t huge_page_size;
        (void)cuw4_huge_page_sizes(&huge_page_size, 1);
        (void)thread_stats();
        (void)allocator_stats();
        cuw4_reclaim();
        cuw4_cleanup();
    }

    pthread_key_t last_key;

    // Destructors run in the order of keys, so this one comes after the thread guard.
    void on_last_key(void* num_calls) {
        *(uint64*)num_calls = num_malloc_calls;
    }

    // The number of calls made by a thread from its first instruction until its thread guard is destroyed, ~0 on failure.
    uint64 calls_of_thread() {
        uint64 num_calls = ~uint64{};
        pthread_t thread;
        int error = pthread_create(&thread, nullptr, [](void* result) -> void* {
            num_malloc_calls = 0;
            pthread_setspecific(last_key, result);
            use_everything();
            return nullptr;
        }, &num_calls);
        return error || pthread_join(thread, nullptr) ? ~uint64{} : num_calls;
    }

    struct Config {
        const char* name;
        const char* text;
        const char* stderr_pattern;
    };

    void PrintTo(const Config& config, std::ostream* out) {
        *out << config.name;
    }

    struct ApiMalloc : testing::TestWithParam<Config> {
        template<class Job>
        void run(Job&& job) {
            expect_fresh_success(GetParam().text, job, GetParam().stderr_pattern);
        }
    };
}

INSTANTIATE_TEST_SUITE_P(Configs, ApiMalloc, testing::Values(
    Config{"default", "", "^$"},
    Config{"full", full_config, "^$"},
    Config{"broken", broken_config, "malformed(.|\n)*bad value(.|\n)*unknown key(.|\n)*replaced by its defaults"}
));

TEST(MallocCounter, SeesEverything) {
    uint64 num_calls = num_malloc_calls;
    auto expect_calls = [&](const char* what) {
        EXPECT_GT(num_malloc_calls, num_calls) << what;
        num_calls = num_malloc_calls;
    };
    void* volatile ptr = malloc(10);
    expect_calls("malloc");
    free(ptr);
    expect_calls("free");
    // new-expressions may be removed by the compiler
    ptr = ::operator new(10);
    expect_calls("new");
    ::operator delete(ptr);
    expect_calls("delete");
    FILE* file = fopen("/dev/null", "r");
    expect_calls("libc");
    fclose(file);
}

TEST_P(ApiMalloc, AllOperations) {
    run([] {
        uint64 num_calls = num_malloc_calls;
        use_everything();
        JOB_CHECK(num_malloc_calls == num_calls);
        for (uint32 i = 0; i < 100; i++) {
            use_everything();
        }
        JOB_CHECK(num_malloc_calls == num_calls);
        return true;
    });
}

TEST(ApiMallocConfig, Missing) {
    expect_fresh_success("", [] {
        setenv(conf_config_variable, "/no/such/file", 1);
        uint64 num_calls = num_malloc_calls;
        use_everything();
        JOB_CHECK(num_malloc_calls == num_calls);
        return true;
    }, "cannot read /no/such/file");
}

// The first thread creates its tla, the next ones reuse it. The last ones clean up after threads that left memory in use.
TEST_P(ApiMalloc, Threads) {
    run([] {
        JOB_CHECK(pthread_key_create(&last_key, on_last_key) == 0);
        JOB_CHECK(calls_of_thread() == 0);
        JOB_CHECK(allocator_stats().tlas_dying == 1);
        JOB_CHECK(calls_of_thread() == 0);
        use_everything();
        JOB_CHECK(calls_of_thread() == 0);
        return true;
    });
}

TEST_P(ApiMalloc, Fork) {
    run([] {
        // with and without an allocator, then the same in the children
        for (bool use_before : {false, true}) {
            uint64 num_calls = num_malloc_calls;
            if (use_before) {
                use_everything();
            }
            pid_t child = fork();
            JOB_CHECK(num_malloc_calls == num_calls);
            if (child == 0) {
                pid_t grandchild = fork();
                use_everything();
                bool valid = num_malloc_calls == num_calls && (grandchild == 0 || wait_child(grandchild));
                _exit(valid ? 0 : 1);
            }
            JOB_CHECK(wait_child(child));
        }
        return true;
    });
}
