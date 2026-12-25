#include "cuw4/sys/vmem.hpp"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <sys/mman.h>
#include <unistd.h>

#include "common/heap_sharing.hpp"
#include "common/processes.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/sys/huge_pages.hpp"

using namespace cuw4;

namespace {
    constexpr uint64 mib = 1 << 20;
    constexpr uint64 gib = 1 << 30;

    struct VMemTest : testing::TestWithParam<HeapSharing> {
        VMemRange reserve(uint64 size, uint64 alignment = 1) {
            return vmem_reserve(size, alignment, GetParam());
        }

        VMemRange reserve_committed(uint64 size, uint64 alignment = 1) {
            VMemRange range = reserve(size, alignment);
            EXPECT_TRUE(range && vmem_commit(range.ptr, range.size, GetParam()));
            return range;
        }

        uint64 page = vmem_page_size();
    };

    using VMemDeathTest = VMemTest;

    char* bytes(VMemRange range, uint64 offset = 0) {
        return (char*)range.ptr + offset;
    }

    bool is_filled_with(const char* data, uint64 size, char value) {
        for (uint64 i = 0; i < size; i++) {
            if (data[i] != value) {
                return false;
            }
        }
        return true;
    }

    bool is_mapped(void* ptr, uint64 size) {
        std::vector<unsigned char> pages(size / vmem_page_size());
        return mincore(ptr, size, pages.data()) == 0;
    }

    uint64 num_resident_pages(void* ptr, uint64 size) {
        std::vector<unsigned char> pages(size / vmem_page_size());
        EXPECT_EQ(mincore(ptr, size, pages.data()), 0);
        uint64 count = 0;
        for (unsigned char page : pages) {
            count += page & 1;
        }
        return count;
    }

    // What the system says about the mapping that contains the pointer.
    struct Mapping {
        uint64 start{};
        uint64 offset{};
        std::string flags;
    };

    Mapping find_mapping(const void* ptr) {
        std::ifstream smaps{"/proc/self/smaps"};
        std::string line;
        Mapping mapping;
        bool found = false;
        while (std::getline(smaps, line)) {
            uint64 start, end, offset;
            if (std::sscanf(line.c_str(), "%" SCNx64 "-%" SCNx64 " %*s %" SCNx64, &start, &end, &offset) == 3) {
                found = start <= (uint64)ptr && (uint64)ptr < end;
                if (found) {
                    mapping = {start, offset, ""};
                }
            } else if (found && line.starts_with("VmFlags:")) {
                mapping.flags = line.substr(std::strlen("VmFlags:")) + " ";
            }
        }
        return mapping;
    }

    bool has_free_huge_pages(uint64 size_log2, uint64 count) {
        std::ostringstream path;
        path << "/sys/kernel/mm/hugepages/hugepages-" << (uint64{1} << (size_log2 - 10)) << "kB/free_hugepages";
        std::ifstream file{path.str()};
        uint64 free = 0;
        return file >> free && free >= count;
    }
}

INSTANTIATE_TEST_SUITE_P(HeapSharing, VMemTest, testing::Values(HeapSharing::Private, HeapSharing::Shared));
INSTANTIATE_TEST_SUITE_P(HeapSharing, VMemDeathTest, testing::Values(HeapSharing::Private, HeapSharing::Shared));

TEST(VMem, PageSize) {
    EXPECT_EQ(vmem_page_size(), (uint64)sysconf(_SC_PAGESIZE));
}

TEST_P(VMemTest, ReserveRoundsSizeAndAlignmentUp) {
    for (uint64 size : {uint64{1}, page - 1, page, page + 1, 3 * page}) {
        VMemRange range = reserve(size, 1);
        ASSERT_TRUE(range);
        EXPECT_EQ(range.size, align(size, page));
        EXPECT_TRUE(is_aligned(range.ptr, page));
        EXPECT_TRUE(vmem_release(range));
    }
}

TEST_P(VMemTest, ReserveIsAligned) {
    for (uint64 alignment = page; alignment <= 4 * gib; alignment *= 2) {
        for (uint64 size : {page, 2 * mib, 2 * mib + page}) {
            VMemRange range = reserve_committed(size, alignment);
            ASSERT_TRUE(range);
            EXPECT_EQ(range.size, size);
            EXPECT_TRUE(is_aligned(range.ptr, alignment)) << range.ptr << " " << alignment;
            *bytes(range) = 1;
            *bytes(range, size - 1) = 1;
            EXPECT_TRUE(vmem_release(range));
        }
    }
}

TEST_P(VMemTest, InvalidReserve) {
    constexpr uint64 max = std::numeric_limits<uint64>::max();
    EXPECT_FALSE(reserve(0));
    EXPECT_FALSE(reserve(max));
    EXPECT_FALSE(reserve(max - page + 1));
    EXPECT_FALSE(reserve(uint64{1} << 60));
    EXPECT_FALSE(reserve(uint64{1} << 63, uint64{1} << 63));
    EXPECT_FALSE(reserve(page, uint64{1} << 63));

    testing::internal::CaptureStderr();
    EXPECT_FALSE(reserve(page, 0));
    EXPECT_FALSE(reserve(page, 3 * page));
    testing::internal::GetCapturedStderr();
}

// more than there is physical memory
TEST_P(VMemTest, BigReserveIsUsable) {
    VMemRange range = reserve(400 * gib, 2 * mib);
    ASSERT_TRUE(range);
    for (uint64 offset : {uint64{0}, 200 * gib, 400 * gib - page}) {
        ASSERT_TRUE(vmem_commit(bytes(range, offset), page, GetParam()));
        *bytes(range, offset) = 1;
    }
    EXPECT_TRUE(vmem_release(range));
}

// address space would run out if anything was left behind
TEST_P(VMemTest, ReleaseReturnsAddressSpace) {
    for (uint64 i = 0; i < 4096; i++) {
        VMemRange range = reserve(64 * gib, 64 * gib);
        ASSERT_TRUE(range) << i;
        ASSERT_TRUE(vmem_release(range));
    }
}

TEST_P(VMemTest, Release) {
    VMemRange range = reserve_committed(4 * page);
    EXPECT_TRUE(is_mapped(range.ptr, range.size));
    EXPECT_TRUE(vmem_release(range));
    EXPECT_FALSE(is_mapped(range.ptr, range.size));
    EXPECT_FALSE(vmem_release({}));
}

TEST_P(VMemTest, CommitIsIdempotent) {
    VMemRange range = reserve(4 * page);
    ASSERT_TRUE(vmem_commit(range.ptr, 2 * page, GetParam()));
    EXPECT_TRUE(is_filled_with(bytes(range), 2 * page, 0));
    std::memset(range.ptr, 1, 2 * page);
    ASSERT_TRUE(vmem_commit(range.ptr, range.size, GetParam()));
    EXPECT_TRUE(is_filled_with(bytes(range), 2 * page, 1));
    EXPECT_TRUE(is_filled_with(bytes(range, 2 * page), 2 * page, 0));
    EXPECT_TRUE(vmem_release(range));
}

TEST_P(VMemTest, DecommitReturnsMemory) {
    VMemRange range = reserve_committed(4 * mib, 2 * mib);
    std::memset(range.ptr, 1, range.size);
    EXPECT_EQ(num_resident_pages(range.ptr, range.size), range.size / page);

    // neighbours are not affected
    ASSERT_TRUE(vmem_decommit(bytes(range, mib), 2 * mib, GetParam()));
    EXPECT_EQ(num_resident_pages(bytes(range, mib), 2 * mib), 0u);
    EXPECT_TRUE(is_filled_with(bytes(range), mib, 1));
    EXPECT_TRUE(is_filled_with(bytes(range, 3 * mib), mib, 1));

    ASSERT_TRUE(vmem_commit(bytes(range, mib), 2 * mib, GetParam()));
    EXPECT_TRUE(is_filled_with(bytes(range, mib), 2 * mib, 0));
    std::memset(bytes(range, mib), 2, 2 * mib);
    EXPECT_TRUE(is_filled_with(bytes(range, mib), 2 * mib, 2));
    EXPECT_TRUE(vmem_release(range));
}

TEST_P(VMemTest, FailuresOfSystemAreReported) {
    VMemRange range = reserve_committed(page);
    EXPECT_FALSE(vmem_decommit(bytes(range, 1), page, GetParam()));
    EXPECT_FALSE(vmem_advise_huge(bytes(range, 1), page));
    EXPECT_FALSE(vmem_populate(bytes(range, 1), page));
    EXPECT_TRUE(vmem_release(range));

    EXPECT_FALSE(vmem_decommit(range.ptr, page, GetParam()));
    EXPECT_FALSE(vmem_advise_huge(range.ptr, page));
    EXPECT_FALSE(vmem_populate(range.ptr, page));
    if (GetParam() == HeapSharing::Private) {
        EXPECT_FALSE(vmem_commit(range.ptr, page, GetParam()));
    }
}

TEST_P(VMemDeathTest, PrivateMemoryIsAccessibleOnlyIfCommitted) {
    VMemRange range = reserve(2 * page);
    volatile char* data = bytes(range);
    if (GetParam() == HeapSharing::Private) {
        EXPECT_DEATH(data[0] = 1, "");
        ASSERT_TRUE(vmem_commit(range.ptr, page, GetParam()));
        data[0] = 1;
        EXPECT_DEATH(data[page] = 1, "");
        ASSERT_TRUE(vmem_decommit(range.ptr, page, GetParam()));
        EXPECT_DEATH(data[0] = 1, "");
    } else {
        data[0] = 1;
        ASSERT_TRUE(vmem_decommit(range.ptr, page, GetParam()));
        EXPECT_EQ(data[0], 0);
    }
    EXPECT_TRUE(vmem_release(range));
}

TEST_P(VMemTest, VisibilityAfterFork) {
    bool shared = GetParam() == HeapSharing::Shared;
    VMemRange range = reserve(2 * page);
    ASSERT_TRUE(vmem_commit(range.ptr, page, GetParam()));
    *bytes(range) = 1;
    // the second page is committed by the child
    ASSERT_TRUE(run_child([&] {
        if (*bytes(range) != 1 || !vmem_commit(bytes(range, page), page, GetParam())) {
            return false;
        }
        *bytes(range) = 2;
        *bytes(range, page) = 3;
        return true;
    }));
    EXPECT_EQ(*bytes(range), shared ? 2 : 1);
    if (shared) {
        EXPECT_EQ(*bytes(range, page), 3);
    }

    ASSERT_TRUE(run_child([&] { return vmem_decommit(range.ptr, page, GetParam()); }));
    EXPECT_EQ(*bytes(range), shared ? 0 : 1);
    EXPECT_TRUE(vmem_release(range));
}

TEST_P(VMemTest, Populate) {
    VMemRange range = reserve(mib);
    if (GetParam() == HeapSharing::Private) {
        EXPECT_FALSE(vmem_populate(range.ptr, range.size));
    }
    ASSERT_TRUE(vmem_commit(range.ptr, range.size, GetParam()));
    EXPECT_EQ(num_resident_pages(range.ptr, range.size), 0u);
    EXPECT_TRUE(vmem_populate(range.ptr, range.size));
    EXPECT_EQ(num_resident_pages(range.ptr, range.size), range.size / page);
    EXPECT_TRUE(vmem_release(range));
}

TEST_P(VMemTest, AdviseHuge) {
    if (access("/sys/kernel/mm/transparent_hugepage", F_OK) != 0) {
        GTEST_SKIP() << "transparent huge pages are not supported by the system";
    }
    VMemRange range = reserve(4 * mib, 2 * mib);
    ASSERT_TRUE(range);
    EXPECT_EQ(find_mapping(range.ptr).flags.find(" hg "), std::string::npos);
    EXPECT_TRUE(vmem_advise_huge(range.ptr, range.size));
    // the advice survives commit and decommit
    ASSERT_TRUE(vmem_commit(range.ptr, 2 * mib, GetParam()));
    ASSERT_TRUE(vmem_decommit(range.ptr, 2 * mib, GetParam()));
    ASSERT_TRUE(vmem_commit(range.ptr, 2 * mib, GetParam()));
    EXPECT_NE(find_mapping(range.ptr).flags.find(" hg "), std::string::npos);
    std::memset(range.ptr, 1, 2 * mib);
    EXPECT_TRUE(vmem_release(range));
}

// A core dump of a process would allocate the whole shared range.
TEST_P(VMemTest, OnlyPrivateMemoryIsDumped) {
    VMemRange range = reserve_committed(4 * page);
    bool excluded = find_mapping(range.ptr).flags.find(" dd") != std::string::npos;
    EXPECT_EQ(excluded, GetParam() == HeapSharing::Shared);
    vmem_release(range);
}

// Shared memory gets transparent huge pages only if the offset inside of the mapping is aligned like the address.
TEST(VMem, SharedMappingStartsAtAlignedAddress) {
    VMemRange ranges[16];
    for (VMemRange& range : ranges) {
        range = vmem_reserve(2 * mib + vmem_page_size(), 2 * mib, HeapSharing::Shared);
        ASSERT_TRUE(range);
        Mapping mapping = find_mapping(range.ptr);
        EXPECT_EQ(mapping.start, (uint64)range.ptr);
        EXPECT_EQ(mapping.offset, 0u);
    }
    for (VMemRange& range : ranges) {
        EXPECT_TRUE(vmem_release(range));
    }
}

TEST(VMemHugeTlb, RejectedRequestsKeepRange) {
    VMemRange range = vmem_reserve(4 * mib, 2 * mib, HeapSharing::Shared);
    ASSERT_TRUE(range);
    std::memset(range.ptr, 1, range.size);

    testing::internal::CaptureStderr();
    EXPECT_FALSE(vmem_map_hugetlb(range.ptr, 2 * mib, 0));
    EXPECT_FALSE(vmem_map_hugetlb(range.ptr, 2 * mib, 64));
    EXPECT_FALSE(vmem_map_hugetlb(range.ptr, mib, 21));
    EXPECT_FALSE(vmem_map_hugetlb(bytes(range, mib), 2 * mib, 21));
    testing::internal::GetCapturedStderr();

    for (uint64 size_log2 : {12, 13, 20}) {
        ASSERT_FALSE(system_huge_page_sizes().contains(size_log2));
        EXPECT_FALSE(vmem_map_hugetlb(range.ptr, 2 * mib, size_log2)) << size_log2;
    }
    EXPECT_TRUE(is_filled_with(bytes(range), range.size, 1));
    EXPECT_TRUE(vmem_release(range));
}

// The mapping succeeds without free pages. The lack of them must be a failure of populate, not a signal.
TEST(VMemHugeTlb, PopulateFailsWithoutFreePages) {
    if (!system_huge_page_sizes().contains(21)) {
        GTEST_SKIP() << "hugetlb pages of 2 MiB are not supported by the system";
    }
    if (has_free_huge_pages(21, 1)) {
        GTEST_SKIP() << "the system has free hugetlb pages of 2 MiB";
    }
    VMemRange range = vmem_reserve(6 * mib, 2 * mib, HeapSharing::Shared);
    ASSERT_TRUE(range);
    std::memset(range.ptr, 1, range.size);
    ASSERT_TRUE(vmem_map_hugetlb(bytes(range, 2 * mib), 2 * mib, 21));
    EXPECT_NE(find_mapping(bytes(range, 2 * mib)).flags.find(" ht "), std::string::npos);
    EXPECT_FALSE(vmem_populate(bytes(range, 2 * mib), 2 * mib));

    // neighbours are not affected
    EXPECT_TRUE(is_filled_with(bytes(range), 2 * mib, 1));
    EXPECT_TRUE(is_filled_with(bytes(range, 4 * mib), 2 * mib, 1));
    EXPECT_TRUE(vmem_release(range));
    EXPECT_FALSE(is_mapped(range.ptr, range.size));
}

TEST(VMemHugeTlb, PopulatedPagesAreShared) {
    if (!has_free_huge_pages(21, 1)) {
        GTEST_SKIP() << "the system has no free hugetlb pages of 2 MiB";
    }
    VMemRange range = vmem_reserve(2 * mib, 2 * mib, HeapSharing::Shared);
    ASSERT_TRUE(range);
    ASSERT_TRUE(vmem_map_hugetlb(range.ptr, range.size, 21));
    ASSERT_TRUE(vmem_populate(range.ptr, range.size));
    EXPECT_TRUE(run_child([&] {
        std::memset(range.ptr, 1, range.size);
        return true;
    }));
    EXPECT_TRUE(is_filled_with(bytes(range), range.size, 1));
    EXPECT_TRUE(vmem_release(range));
}
