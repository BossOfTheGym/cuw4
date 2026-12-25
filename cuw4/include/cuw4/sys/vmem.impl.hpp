#pragma once

#include <sys/mman.h>
#include <unistd.h>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/sys/vmem.hpp"

namespace cuw4 {
    inline uint64 vmem_page_size() {
        static const uint64 page_size = getpagesize();
        return page_size;
    }

    inline VMemRange vmem_reserve(uint64 size, uint64 alignment, HeapSharing sharing) {
        if (CUW4_FAILS(is_alignment(alignment), "not an alignment")) {
            return {};
        }
        uint64 page_size = vmem_page_size();
        alignment = alignment > page_size ? alignment : page_size;
        size = align(size, page_size);
        uint64 raw_size = size + (alignment - page_size);
        if (!size || raw_size < size) {
            return {};
        }

        constexpr int flags = MAP_ANONYMOUS | MAP_NORESERVE;
        void* raw = mmap(nullptr, raw_size, PROT_NONE, flags | MAP_PRIVATE, -1, 0);
        if (raw == MAP_FAILED) {
            return {};
        }
        uint64 head = align((uint64)raw, alignment) - (uint64)raw;
        uint64 tail = raw_size - head - size;
        void* ptr = advance_ptr(raw, head);
        if (head) {
            munmap(raw, head);
        }
        if (tail) {
            munmap(advance_ptr(ptr, size), tail);
        }

        // The shared mapping is created at the aligned address and not trimmed like the private one: huge pages of shared memory
        // require that the offset inside of the mapping is aligned as well as the address.
        if (sharing == HeapSharing::Shared
            && mmap(ptr, size, PROT_READ | PROT_WRITE, flags | MAP_SHARED | MAP_FIXED, -1, 0) == MAP_FAILED) {
            munmap(ptr, size);
            return {};
        }
        // Otherwise a core dump of one process allocates every page of the range, and other processes keep them.
        if (sharing == HeapSharing::Shared && madvise(ptr, size, MADV_DONTDUMP) != 0) {
            munmap(ptr, size);
            return {};
        }
        return {ptr, size};
    }

    inline bool vmem_release(VMemRange range) {
        return munmap(range.ptr, range.size) == 0;
    }

    inline bool vmem_commit(void* ptr, uint64 size, HeapSharing sharing) {
        return sharing == HeapSharing::Shared || mprotect(ptr, size, PROT_READ | PROT_WRITE) == 0;
    }

    inline bool vmem_decommit(void* ptr, uint64 size, HeapSharing sharing) {
        if (sharing == HeapSharing::Shared) {
            return madvise(ptr, size, MADV_REMOVE) == 0;
        }
        return madvise(ptr, size, MADV_DONTNEED) == 0 && mprotect(ptr, size, PROT_NONE) == 0;
    }

    inline bool vmem_advise_huge(void* ptr, uint64 size) {
        return madvise(ptr, size, MADV_HUGEPAGE) == 0;
    }

    inline bool vmem_map_hugetlb(void* ptr, uint64 size, uint64 page_size_log2) {
        // The system would round the size up and replace the memory behind the range. Zero means the default size for it.
        if (CUW4_FAILS(page_size_log2 > 0 && page_size_log2 < bitsize<uint64>(), "invalid huge page size")
            || CUW4_FAILS(is_aligned((uint64)ptr | size, intpow2(page_size_log2)), "range is not aligned to the huge page")) {
            return false;
        }
        int flags = MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED | MAP_HUGETLB | (int)(page_size_log2 << MAP_HUGE_SHIFT);
        return mmap(ptr, size, PROT_READ | PROT_WRITE, flags, -1, 0) != MAP_FAILED;
    }

    inline bool vmem_populate(void* ptr, uint64 size) {
        return madvise(ptr, size, MADV_POPULATE_WRITE) == 0;
    }
}
