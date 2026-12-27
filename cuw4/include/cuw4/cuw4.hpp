#pragma once

// Public interface of cuw4. Can be used from C.
//
// Allocation:
// * What was passed to allocate is passed to free: the same size and the same alignment. Any thread can free any memory.
// * Any size and alignment within the limits is supported, everything else gives a null pointer. The alignment is a power of two. Size 0 is
//   treated as 1, an alignment less than the minimum is treated as the minimum.
// * A null pointer is also returned if there is no memory or if there are more threads than max_threads in the config.
// * A free that is known to be invalid aborts the program. More errors are detected if diagnostics are enabled in the config.
//
// Config: the file named by the environment variable CUW4_CONFIG, see cuw4.conf. It is read once, by the first call that needs it or by
// the first fork. Without the variable all values are default.
//
// Threads: everything is thread-safe, nothing is async-signal-safe. The functions can be used in destructors of thread local variables
// and of pthread keys. Memory allocated by a thread stays valid after its death. No function is a cancellation point.
//
// Fork, depends on heap_sharing in the config:
// * private: the child can read and write its copies of the memory of the parent but cannot reuse them. Freeing them does nothing except
//   for counting, see abandoned_frees.
// * shared: the parent and the child use the same heap, both can free memory of each other. It does not matter if anything was allocated
//   before the fork. Limits of the config are common for all processes. Core dumps do not contain the heap.
// * A child created bypassing the fork handlers (vfork, clone) must not use cuw4.
// * Fork handlers of the program may use cuw4 if they were registered after it was loaded. This matters only for dlopen.
//
// Malloc: cuw4 never calls malloc and the like, neither directly nor through libc. There is one exception. Fork handlers are
// registered when the library is loaded, and glibc allocates memory for its list of handlers if there are already 48 of them.

#include <stdint.h>

#define CUW4_API __attribute__((visibility("default")))

#ifdef __cplusplus
extern "C" {
#endif

// Categories keep memory with different lifetimes apart: allocations of different categories never share a chunk.
typedef enum cuw4_category {
    CUW4_CATEGORY_GENERAL,
    CUW4_CATEGORY_SHORT_TERM,
    CUW4_CATEGORY_LONG_TERM,
    CUW4_CATEGORY_HUGE, // memory of the additional chunk allocator, [rca_huge] in the config
    CUW4_NUM_CATEGORIES
} cuw4_category;

CUW4_API void* cuw4_alloc(uint64_t size, uint64_t alignment);
CUW4_API void* cuw4_alloc_short_term(uint64_t size, uint64_t alignment);
CUW4_API void* cuw4_alloc_long_term(uint64_t size, uint64_t alignment);
// Not only for big allocations: takes memory of any size from the additional chunk allocator, which can use huge pages. Always a null
// pointer if [rca_huge] is disabled in the config.
CUW4_API void* cuw4_alloc_huge(uint64_t size, uint64_t alignment);

// `count` equal allocations next to each other in one operation, category general. Returns the first one, the distance between them is
// `size` rounded up to the alignment, but at least to cuw4_min_alignment(). Each of them is freed separately, as if it was allocated by
// cuw4_alloc(size, alignment): in any order and by any thread. A null pointer if the count is 0 or if the whole batch is greater than
// cuw4_max_alloc_size().
CUW4_API void* cuw4_alloc_batch(uint64_t count, uint64_t size, uint64_t alignment);

// Memory of any category. A null pointer is ignored.
CUW4_API void cuw4_free(void* ptr, uint64_t size, uint64_t alignment);

// Pointer together with everything needed to free it. ptr is null if the allocation has failed.
typedef struct cuw4_handle {
    void* ptr;
    uint64_t size : 48;
    uint64_t alignment_log2 : 8;
    uint64_t reserved : 8; // zero
} cuw4_handle;

CUW4_API cuw4_handle cuw4_alloc_handle(uint64_t size, uint64_t alignment);
// A handle with a null pointer is ignored.
CUW4_API void cuw4_free_handle(cuw4_handle handle);

// Smaller sizes and alignments are allowed, but take as much memory as the minimum.
CUW4_API uint64_t cuw4_min_alloc_size(void);
CUW4_API uint64_t cuw4_min_alignment(void);
// for all functions but cuw4_alloc_huge
CUW4_API uint64_t cuw4_max_alloc_size(void);
// for cuw4_alloc_huge, zero if it is disabled
CUW4_API uint64_t cuw4_max_alloc_size_huge(void);
CUW4_API uint64_t cuw4_max_alignment(void);

// Sizes of explicit huge pages (hugetlb) supported by the system. Returns their number and writes at most `capacity` of them.
CUW4_API uint64_t cuw4_huge_page_sizes(uint64_t* sizes_log2, uint64_t capacity);

// Memory comes back by itself while threads allocate and free. These functions are for those who cannot wait.

// Takes back memory of the calling thread that was freed by other threads. Gives away all its chunks that are not in use: to the system or,
// if `retain` is on or if they consist of explicit huge pages, to other threads. Chunks that wait for any thread, see `region_cache_size_log2`
// in cuw4.conf, are returned to the system too.
CUW4_API void cuw4_reclaim(void);
// Does a limited part of the cleaning up after dead threads.
CUW4_API void cuw4_cleanup(void);

// Statistics. Every value is exact, relations between them are not guaranteed while other threads work.
// Bytes of allocations are what they take: the size of the pool, see [pool] in cuw4.conf, or the size rounded up to the minimum alignment.

typedef struct cuw4_amount {
    uint64_t count;
    uint64_t bytes;
} cuw4_amount;

typedef struct cuw4_thread_stats_t {
    // since the first operation of the thread
    cuw4_amount allocated;
    cuw4_amount freed;          // memory of the thread
    cuw4_amount freed_remotely; // memory of other threads
    cuw4_amount reclaimed;      // chunks and bytes in them freed by other threads

    // what the thread owns, may be inherited from a dead thread
    cuw4_amount chunks[CUW4_NUM_CATEGORIES];
    cuw4_amount cached_chunks;  // not in use
    uint64_t postponed_arenas;  // chunks with memory freed by other threads that is not taken back yet
} cuw4_thread_stats_t;

// Chunks of one size.
typedef struct cuw4_region_stats {
    uint64_t total;
    uint64_t used;
    uint64_t committed; // used and retained
} cuw4_region_stats;

#define CUW4_MAX_REGIONS 8

// The first region has chunks of the minimum size, every next one has twice as big chunks.
typedef struct cuw4_rca_stats {
    uint64_t num_regions;
    cuw4_region_stats regions[CUW4_MAX_REGIONS];
} cuw4_rca_stats;

typedef struct cuw4_allocator_stats_t {
    cuw4_rca_stats rca;
    cuw4_rca_stats rca_huge; // no regions if it is disabled

    // sums over all threads, dead ones with memory in use included
    cuw4_amount chunks[CUW4_NUM_CATEGORIES];
    cuw4_amount cached_chunks;

    // Thread local allocators by state. The number of all of them except free ones is limited by max_threads.
    uint64_t tlas_free;
    uint64_t tlas_alive;
    uint64_t tlas_dying;     // the thread is about to die
    uint64_t tlas_dead;      // the thread is dead, some of its memory is in use
    uint64_t tlas_corrupted; // the process ended in the middle of an operation, the memory is lost

    uint64_t abandoned_frees; // frees of memory that belongs to the parent process
} cuw4_allocator_stats_t;

// All zeros if the thread or the process has not used the allocator yet.
CUW4_API void cuw4_thread_stats(cuw4_thread_stats_t* stats);
CUW4_API void cuw4_allocator_stats(cuw4_allocator_stats_t* stats);

#ifdef __cplusplus
}
#endif
