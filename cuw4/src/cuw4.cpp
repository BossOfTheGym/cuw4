#include "cuw4/cuw4.hpp"

#include "cuw4/alloc/process.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/sys/huge_pages.hpp"

using namespace cuw4;

namespace {
    // The last reserve is memory of dead threads.
    [[gnu::cold, gnu::noinline]] void* allocate_after_cleanup(
        TlaMemoryView view, ArenaCategory category, uint64 size, uint64 alignment
    ) {
        if (!view.allocator->limits.allow(category, size, alignment)) {
            return nullptr;
        }
        TlaRegistryView{view.allocator}.cleanup_all();
        return view.allocate(category, size, alignment);
    }

    // Everything but the hot path is in functions of its own: they end the hot path, so it does not need to save anything for them.

    [[gnu::noinline]] void* allocate_any(ArenaCategory category, uint64 size, uint64 alignment) {
        ThreadLocalAllocator* tla = thread_state.tla;
        if (!tla) [[unlikely]] {
            tla = start_thread();
            if (!tla) {
                return nullptr;
            }
        }
        TlaMemoryView view{current_allocator(), tla};
        TlaOperationScope scope{tla};
        void* ptr = view.allocate(category, size, alignment);
        if (!ptr) [[unlikely]] {
            ptr = allocate_after_cleanup(view, category, size, alignment);
        }
        TlaRegistryView{view.allocator}.maintain(tla);
        return ptr;
    }

    // always_inline: the category is a constant in every function of the interface, it decides what segments there are
    [[gnu::always_inline]] inline void* allocate(ArenaCategory category, uint64 size, uint64 alignment) {
        ThreadLocalAllocator* tla = thread_state.tla;
        if ((uses_pools(category) || uses_segment_arenas(category)) && tla) [[likely]] {
            TlaMemoryView view{current_allocator(), tla};
            // a size that fits is allowed, zero does not fit
            const AllocatorLimits& limits = view.allocator->limits;
            const uint64 full = full_size(size, alignment);
            if (limits.fits_segments(category, full) && alignment <= limits.max_alignment && is_alignment(alignment)) [[likely]] {
                TlaOperationScope scope{tla};
                if (void* ptr = view.allocate_from_segments(category, size, alignment, full)) [[likely]] {
                    TlaRegistryView{view.allocator}.maintain(tla);
                    return ptr;
                }
            }
        }
        return allocate_any(category, size, alignment);
    }

    [[gnu::noinline]] void deallocate_any(void* ptr, uint64 size, uint64 alignment) {
        ThreadLocalAllocator* tla = thread_state.tla;
        TlaMemoryView view{current_allocator(), tla};
        TlaOperationScope scope{tla};
        view.deallocate(ptr, size, alignment);
        TlaRegistryView{view.allocator}.maintain(tla);
    }

    // The chunk of the pointer is known already.

    [[gnu::noinline]] void deallocate_own(ChunkHandle* handle, void* ptr, uint64 size, uint64 alignment) {
        ThreadLocalAllocator* tla = thread_state.tla;
        TlaMemoryView view{current_allocator(), tla};
        TlaOperationScope scope{tla};
        view.deallocate_own(handle, ptr, size, alignment);
        TlaRegistryView{view.allocator}.maintain(tla);
    }

    [[gnu::noinline]] void deallocate_remote(ChunkHandle* handle, void* ptr, uint64 size, uint64 alignment) {
        ThreadLocalAllocator* tla = thread_state.tla;
        TlaMemoryView view{current_allocator(), tla};
        TlaOperationScope scope{tla};
        TlaMemoryView::deallocate_remote(view, handle, ptr, size, alignment);
        TlaRegistryView{view.allocator}.maintain(tla);
    }

    // A thread that only frees needs a tla too: somebody has to clean up after dead threads. But it can do without it, and an
    // attempt to get one is expensive if all of them are occupied, so it is made only once.
    [[gnu::noinline]] void deallocate_without_tla(void* ptr, uint64 size, uint64 alignment) {
        Allocator* allocator = obtain_allocator();
        if (!allocator) {
            // the pointer can belong only to the parent process
            CUW4_CHECK(process_state.abandoned, "invalid free: nothing has been allocated");
            return;
        }
        if (!thread_state.refused && start_thread()) {
            deallocate_any(ptr, size, alignment);
        } else {
            TlaMemoryView{allocator, nullptr}.deallocate(ptr, size, alignment);
        }
    }
}

void* cuw4_alloc(uint64_t size, uint64_t alignment) {
    return allocate(ArenaCategory::General, size, alignment);
}

void* cuw4_alloc_short_term(uint64_t size, uint64_t alignment) {
    return allocate(ArenaCategory::ShortTerm, size, alignment);
}

void* cuw4_alloc_long_term(uint64_t size, uint64_t alignment) {
    return allocate(ArenaCategory::LongTerm, size, alignment);
}

void* cuw4_alloc_huge(uint64_t size, uint64_t alignment) {
    return allocate(ArenaCategory::Huge, size, alignment);
}

void* cuw4_alloc_batch(uint64_t count, uint64_t size, uint64_t alignment) {
    constexpr ArenaCategory category = ArenaCategory::General;
    ThreadLocalAllocator* tla = thread_state.tla ? thread_state.tla : start_thread();
    if (!tla) {
        return nullptr;
    }
    TlaMemoryView view{current_allocator(), tla};
    TlaOperationScope scope{tla};
    void* ptr = view.allocate_batch(category, count, size, alignment);
    if (!ptr && view.allocator->limits.batch_layout(category, count, size, alignment)) {
        TlaRegistryView{view.allocator}.cleanup_all();
        ptr = view.allocate_batch(category, count, size, alignment);
    }
    TlaRegistryView{view.allocator}.maintain(tla);
    return ptr;
}

void cuw4_free(void* ptr, uint64_t size, uint64_t alignment) {
    if (!ptr) [[unlikely]] {
        return;
    }
    ThreadLocalAllocator* tla = thread_state.tla;
    if (!tla) [[unlikely]] {
        deallocate_without_tla(ptr, size, alignment);
        return;
    }
    TlaMemoryView view{current_allocator(), tla};
    ChunkHandle* handle = view.find_handle(ptr);
    if (!handle) [[unlikely]] {
        deallocate_any(ptr, size, alignment);
        return;
    }
    const ChunkHeader header = handle->header;
    if (header.owner() != tla) {
        deallocate_remote(handle, ptr, size, alignment);
        return;
    }
    {
        TlaOperationScope scope{tla};
        if (view.deallocate_to_segments(handle, ArenaType::from_raw(header.type()), ptr, size, alignment)) [[likely]] {
            TlaRegistryView{view.allocator}.maintain(tla);
            return;
        }
    }
    deallocate_own(handle, ptr, size, alignment);
}

cuw4_handle cuw4_alloc_handle(uint64_t size, uint64_t alignment) {
    void* ptr = cuw4_alloc(size, alignment);
    if (!ptr) {
        return {};
    }
    return {.ptr = ptr, .size = size, .alignment_log2 = intlog2(alignment), .reserved = 0};
}

void cuw4_free_handle(cuw4_handle handle) {
    cuw4_free(handle.ptr, handle.size, intpow2(handle.alignment_log2));
}

uint64_t cuw4_min_alloc_size() {
    return conf_min_alloc_size;
}

uint64_t cuw4_min_alignment() {
    return conf_min_alignment;
}

uint64_t cuw4_max_alloc_size() {
    return intpow2(process_options().rca.max_chunk_size_log2);
}

uint64_t cuw4_max_alloc_size_huge() {
    const HugeRcaOptions& huge = process_options().rca_huge;
    return huge.enabled ? intpow2(huge.config.max_chunk_size_log2) : 0;
}

uint64_t cuw4_max_alignment() {
    return intpow2(process_options().allocator.max_alignment_log2);
}

uint64_t cuw4_huge_page_sizes(uint64_t* sizes_log2, uint64_t capacity) {
    // creation of the allocator needs the sizes too, so the lock keeps their initialization from being interrupted by a fork
    ProcessLockGuard guard;
    const HugePageSizes& sizes = system_huge_page_sizes();
    for (uint64 i = 0; i < sizes.count && i < capacity; i++) {
        sizes_log2[i] = sizes.sizes_log2[i];
    }
    return sizes.count;
}

void cuw4_reclaim() {
    if (Allocator* allocator = current_allocator()) {
        ThreadLocalAllocator* tla = thread_state.tla;
        TlaOperationScope scope{tla};
        if (tla) {
            TlaMemoryView view{allocator, tla};
            view.reclaim(TlaMemoryView::no_limit);
            view.release_idle();
        }
        AllocatorView{allocator}.trim();
    }
}

void cuw4_cleanup() {
    if (Allocator* allocator = current_allocator()) {
        TlaOperationScope scope{thread_state.tla};
        TlaRegistryView{allocator}.cleanup();
    }
}
