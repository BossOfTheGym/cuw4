#pragma once

// Virtual memory. Address space is reserved first, memory is committed and decommitted later, page by page.
// * private: a forked child gets a copy of the memory. Only committed memory is accessible.
// * shared: a forked child shares the memory. Protection is a property of a process, so it cannot be used to track commits
//   made by other processes: the whole range is always accessible, commit does nothing, decommit gives the memory back.
//   For the same reason it is excluded from core dumps: to write one, the system would allocate the whole range.
//
// Ranges passed to commit, decommit, advise and populate must be aligned to the page. Memory is zeroed when it is committed for the
// first time and when it is committed after decommit. Functions that return bool return false on failure, errno tells the reason.

#include "cuw4/base/typedefs.hpp"
#include "cuw4/sys/heap_sharing.hpp"

namespace cuw4 {
    // kind of pages that back a range
    enum class VMemPages : uint32 { Regular, TransparentHuge, HugeTlb };

    struct VMemRange {
        explicit operator bool() const {
            return ptr;
        }

        void* ptr{};
        uint64 size{};
    };

    uint64 vmem_page_size();

    // Size and alignment are rounded up to the page. Returns an empty range on failure.
    VMemRange vmem_reserve(uint64 size, uint64 alignment, HeapSharing sharing);
    bool vmem_release(VMemRange range);

    // Can be repeated for committed memory, its content is kept.
    bool vmem_commit(void* ptr, uint64 size, HeapSharing sharing);
    // The content is lost even on failure. The memory must be committed before the next use in any case.
    bool vmem_decommit(void* ptr, uint64 size, HeapSharing sharing);

    // Asks for transparent huge pages, they are used if the system has them.
    bool vmem_advise_huge(void* ptr, uint64 size);

    // Replaces a part of a shared reserved range by an explicit hugetlb mapping, the previous content is lost.
    // The range must be aligned to the huge page. If it is not, or if there are no pages of such size, the range is left as it is.
    // Success does not mean that there are free huge pages: call vmem_populate before the first access. Must not be decommitted.
    bool vmem_map_hugetlb(void* ptr, uint64 size, uint64 page_size_log2);

    // Allocates pages of accessible memory. Lack of memory is reported as a failure here, on access it would be a signal.
    bool vmem_populate(void* ptr, uint64 size);
}

#include "cuw4/sys/vmem.impl.hpp"
