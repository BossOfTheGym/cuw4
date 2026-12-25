/* The public header is a C header: strict C, all functions and types are used. */

#include "cuw4/cuw4.hpp"

#include <stdio.h>
#include <string.h>

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
            return 1; \
        } \
    } while (0)

_Static_assert(sizeof(cuw4_handle) == 16, "a handle is 16 bytes");

int main(void) {
    CHECK(cuw4_min_alloc_size() == 32 && cuw4_min_alignment() == 32);
    CHECK(cuw4_max_alloc_size() >= 1 << 21 && cuw4_max_alignment() >= 4096);
    CHECK(cuw4_huge_page_sizes(NULL, 0) <= 8);

    void* general = cuw4_alloc(100, 16);
    void* short_term = cuw4_alloc_short_term(100, 64);
    void* long_term = cuw4_alloc_long_term(100, 4096);
    CHECK(general && short_term && long_term);
    CHECK((uintptr_t)short_term % 64 == 0 && (uintptr_t)long_term % 4096 == 0);
    CHECK(cuw4_max_alloc_size_huge() == 0 && !cuw4_alloc_huge(100, 16));
    memset(general, 1, 100);
    cuw4_free(general, 100, 16);
    cuw4_free(short_term, 100, 64);
    cuw4_free(long_term, 100, 4096);
    cuw4_free(NULL, 100, 16);

    cuw4_handle handle = cuw4_alloc_handle(1000, 256);
    CHECK(handle.ptr && handle.size == 1000 && handle.alignment_log2 == 8 && handle.reserved == 0);
    cuw4_free_handle(handle);

    cuw4_thread_stats_t thread;
    cuw4_thread_stats(&thread);
    CHECK(thread.allocated.count == 4 && thread.freed.count == 4);
    CHECK(thread.chunks[CUW4_CATEGORY_SHORT_TERM].count == 1);

    cuw4_reclaim();
    cuw4_cleanup();
    cuw4_allocator_stats_t allocator;
    cuw4_allocator_stats(&allocator);
    CHECK(allocator.tlas_alive == 1 && allocator.rca.num_regions > 0 && allocator.rca.regions[0].used == 0);
    return 0;
}
