#include "adapters.hpp"

#include <cstring>

#include <dlfcn.h>
#include <gnu/libc-version.h>
#include <malloc.h>
#include <stdlib.h>

#include "cuw4/cuw4.hpp"
#include "support.hpp"

namespace bench {
    namespace {
        constexpr uint64_t malloc_alignment = alignof(max_align_t);

        // One call does a limited amount of work. The number is far above the number of threads that a benchmark creates between two trims.
        constexpr uint32_t num_cleanups = 1 << 14;

        void* open_library(const char* path) {
            void* library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            if (!library) {
                fail("cannot load the library: %s", dlerror());
            }
            return library;
        }

        template<class Function>
        void load(void* library, const char* symbol, Function*& function) {
            function = (Function*)dlsym(library, symbol);
            if (!function) {
                fail("no function %s in the library", symbol);
            }
        }

        struct {
            decltype(::malloc)* malloc;
            decltype(::aligned_alloc)* aligned_alloc;
            void (*free_sized)(void* ptr, size_t size);
            void (*free_aligned_sized)(void* ptr, size_t alignment, size_t size);
            // tcmalloc
            void (*mark_thread_idle)();
            void (*release_free_memory)();
            const char* (*version)(int*, int*, const char**);
        } std_like;

        void* std_allocate(uint64_t size, uint64_t alignment) {
            return alignment <= malloc_alignment ? std_like.malloc(size) : std_like.aligned_alloc(alignment, size);
        }

        void std_deallocate(void* ptr, uint64_t size, uint64_t alignment) {
            if (alignment <= malloc_alignment) {
                std_like.free_sized(ptr, size);
            } else {
                std_like.free_aligned_sized(ptr, alignment, size);
            }
        }

        Adapter load_glibc() {
            // sized functions are looked up at run time: they appeared only in glibc 2.43
            load(RTLD_DEFAULT, "malloc", std_like.malloc);
            load(RTLD_DEFAULT, "aligned_alloc", std_like.aligned_alloc);
            load(RTLD_DEFAULT, "free_sized", std_like.free_sized);
            load(RTLD_DEFAULT, "free_aligned_sized", std_like.free_aligned_sized);
            return {
                .allocate = {std_allocate, std_allocate, std_allocate},
                .deallocate = std_deallocate,
                .trim_thread = [] {},
                .trim_process = [] { malloc_trim(0); },
                .version = gnu_get_libc_version(),
            };
        }

        Adapter load_tcmalloc(void* library) {
            load(library, "tc_malloc", std_like.malloc);
            load(library, "tc_memalign", std_like.aligned_alloc);
            load(library, "tc_free_sized", std_like.free_sized);
            load(library, "tc_free_aligned_sized", std_like.free_aligned_sized);
            load(library, "MallocExtension_MarkThreadIdle", std_like.mark_thread_idle);
            load(library, "MallocExtension_ReleaseFreeMemory", std_like.release_free_memory);
            load(library, "tc_version", std_like.version);
            return {
                .allocate = {std_allocate, std_allocate, std_allocate},
                .deallocate = std_deallocate,
                .trim_thread = [] { std_like.mark_thread_idle(); },
                .trim_process = [] { std_like.release_free_memory(); },
                .version = std_like.version(nullptr, nullptr, nullptr),
            };
        }

        struct {
            void* (*malloc)(size_t size);
            void* (*aligned_malloc)(size_t size, size_t alignment);
            void (*free)(void* ptr);
            void (*aligned_free)(void* ptr);
            int (*command)(int command, void* param);
        } tbb;

        // from tbb/scalable_allocator.h
        constexpr int tbbmalloc_clean_all_buffers = 0;
        constexpr int tbbmalloc_clean_thread_buffers = 1;

        void* tbb_allocate(uint64_t size, uint64_t alignment) {
            return alignment <= malloc_alignment ? tbb.malloc(size) : tbb.aligned_malloc(size, alignment);
        }

        void tbb_deallocate(void* ptr, uint64_t, uint64_t alignment) {
            if (alignment <= malloc_alignment) {
                tbb.free(ptr);
            } else {
                tbb.aligned_free(ptr);
            }
        }

        Adapter load_tbbmalloc(void* library) {
            load(library, "scalable_malloc", tbb.malloc);
            load(library, "scalable_aligned_malloc", tbb.aligned_malloc);
            load(library, "scalable_free", tbb.free);
            load(library, "scalable_aligned_free", tbb.aligned_free);
            load(library, "scalable_allocation_command", tbb.command);
            return {
                .allocate = {tbb_allocate, tbb_allocate, tbb_allocate},
                .deallocate = tbb_deallocate,
                .trim_thread = [] { tbb.command(tbbmalloc_clean_thread_buffers, nullptr); },
                .trim_process = [] { tbb.command(tbbmalloc_clean_all_buffers, nullptr); },
                .version = "",
            };
        }

        struct {
            void* (*alloc)(uint64_t size, uint64_t alignment);
            void (*free)(void* ptr, uint64_t size);
            void (*reclaim)();
            void (*cleanup)();
        } cuw3;

        void* cuw3_allocate(uint64_t size, uint64_t alignment) {
            return cuw3.alloc(size, alignment);
        }

        void cuw3_deallocate(void* ptr, uint64_t size, uint64_t) {
            cuw3.free(ptr, size);
        }

        Adapter load_cuw3(void* library) {
            load(library, "cuw3_alloc", cuw3.alloc);
            load(library, "cuw3_free", cuw3.free);
            load(library, "cuw3_reclaim", cuw3.reclaim);
            load(library, "cuw3_cleanup", cuw3.cleanup);
            return {
                .allocate = {cuw3_allocate, cuw3_allocate, cuw3_allocate},
                .deallocate = cuw3_deallocate,
                .trim_thread = [] { cuw3.reclaim(); },
                .trim_process = [] {
                    for (uint32_t i = 0; i < num_cleanups; i++) {
                        cuw3.cleanup();
                    }
                },
                .version = "",
            };
        }

        struct {
            decltype(cuw4_alloc)* alloc;
            decltype(cuw4_alloc_short_term)* alloc_short_term;
            decltype(cuw4_alloc_long_term)* alloc_long_term;
            decltype(cuw4_free)* free;
            decltype(cuw4_reclaim)* reclaim;
            decltype(cuw4_cleanup)* cleanup;
        } cuw4;

        void* cuw4_allocate(uint64_t size, uint64_t alignment) {
            return cuw4.alloc(size, alignment);
        }

        void* cuw4_allocate_short_term(uint64_t size, uint64_t alignment) {
            return cuw4.alloc_short_term(size, alignment);
        }

        void* cuw4_allocate_long_term(uint64_t size, uint64_t alignment) {
            return cuw4.alloc_long_term(size, alignment);
        }

        void cuw4_deallocate(void* ptr, uint64_t size, uint64_t alignment) {
            cuw4.free(ptr, size, alignment);
        }

        enum class Categories { None, Known, ShortTerm };

        Adapter load_cuw4(void* library, Categories categories) {
            load(library, "cuw4_alloc", cuw4.alloc);
            load(library, "cuw4_alloc_short_term", cuw4.alloc_short_term);
            load(library, "cuw4_alloc_long_term", cuw4.alloc_long_term);
            load(library, "cuw4_free", cuw4.free);
            load(library, "cuw4_reclaim", cuw4.reclaim);
            load(library, "cuw4_cleanup", cuw4.cleanup);
            Adapter adapter = {
                .allocate = {cuw4_allocate, cuw4_allocate, cuw4_allocate},
                .deallocate = cuw4_deallocate,
                .trim_thread = [] { cuw4.reclaim(); },
                .trim_process = [] {
                    for (uint32_t i = 0; i < num_cleanups; i++) {
                        cuw4.cleanup();
                    }
                },
                .version = "",
            };
            if (categories == Categories::ShortTerm) {
                for (auto& allocate : adapter.allocate) {
                    allocate = cuw4_allocate_short_term;
                }
            }
            if (categories == Categories::Known) {
                adapter.allocate[(uint32_t)Lifetime::Short] = cuw4_allocate_short_term;
                adapter.allocate[(uint32_t)Lifetime::Long] = cuw4_allocate_long_term;
            }
            return adapter;
        }
    }

    Adapter load_adapter(const char* name, const char* library) {
        auto is = [&](const char* expected) { return strcmp(name, expected) == 0; };
        if (is("glibc")) {
            return load_glibc();
        }
        if (is("tcmalloc")) {
            return load_tcmalloc(open_library(library));
        }
        if (is("tbbmalloc")) {
            return load_tbbmalloc(open_library(library));
        }
        if (is("cuw3")) {
            return load_cuw3(open_library(library));
        }
        if (is("cuw4")) {
            return load_cuw4(open_library(library), Categories::None);
        }
        if (is("cuw4-categories")) {
            return load_cuw4(open_library(library), Categories::Known);
        }
        if (is("cuw4-short-term")) {
            return load_cuw4(open_library(library), Categories::ShortTerm);
        }
        fail("unknown allocator: %s", name);
    }
}
