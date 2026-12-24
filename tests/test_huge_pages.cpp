#include "cuw4/sys/huge_pages.hpp"

#include <filesystem>
#include <string>

#include <gtest/gtest.h>
#include <unistd.h>

using namespace cuw4;

namespace {
    struct TempDir {
        TempDir() {
            std::string name = (std::filesystem::temp_directory_path() / "cuw4_huge_pages_XXXXXX").string();
            path = mkdtemp(name.data());
        }

        ~TempDir() {
            std::filesystem::remove_all(path);
        }

        void add(const std::string& name) const {
            std::filesystem::create_directory(path / name);
        }

        std::filesystem::path path;
    };
}

TEST(HugePages, ParsesDirectoryName) {
    EXPECT_EQ(parse_huge_page_size_log2("hugepages-64kB"), 16u);
    EXPECT_EQ(parse_huge_page_size_log2("hugepages-2048kB"), 21u);
    EXPECT_EQ(parse_huge_page_size_log2("hugepages-1048576kB"), 30u);
}

TEST(HugePages, RejectsOtherNames) {
    for (const char* name : {
             "", ".", "..", "hugepages", "hugepages-", "kB", "hugepages-kB", "hugepages-2048", "hugepages-2048MB",
             "hugepages-2048kB ", "2048kB", "xhugepages-2048kB", "hugepages--2048kB", "hugepages-+2048kB", "hugepages- 2048kB", "hugepages-20x48kB",
             "hugepages-0kB", "hugepages-2047kB", "hugepages-18446744073709551616kB",
         }) {
        EXPECT_EQ(parse_huge_page_size_log2(name), 0u) << name;
    }
}

TEST(HugePages, ScansDirectory) {
    TempDir dir;
    dir.add("hugepages-2048kB");
    dir.add("hugepages-1048576kB");
    dir.add("something-else");
    HugePageSizes sizes = scan_huge_page_sizes(dir.path.c_str());
    EXPECT_EQ(sizes.count, 2u);
    EXPECT_TRUE(sizes.contains(21));
    EXPECT_TRUE(sizes.contains(30));
    EXPECT_FALSE(sizes.contains(16));
    EXPECT_FALSE(sizes.contains(0));
}

// more entries than one read returns, more sizes than there is space for
TEST(HugePages, ScansBigDirectory) {
    TempDir dir;
    for (uint64 i = 0; i < 200; i++) {
        dir.add("something-else-" + std::to_string(i));
    }
    for (uint64 i = 0; i < 2 * HugePageSizes::capacity; i++) {
        dir.add("hugepages-" + std::to_string(uint64{1} << i) + "kB");
    }
    HugePageSizes sizes = scan_huge_page_sizes(dir.path.c_str());
    EXPECT_EQ(sizes.count, HugePageSizes::capacity);
}

TEST(HugePages, MissingDirectory) {
    EXPECT_EQ(scan_huge_page_sizes("/nonexistent/hugepages").count, 0u);
    EXPECT_EQ(scan_huge_page_sizes("/proc/self/maps").count, 0u);
}

TEST(HugePages, SystemSizes) {
    uint64 expected = 0;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator("/sys/kernel/mm/hugepages", error)) {
        uint64 size_log2 = parse_huge_page_size_log2(entry.path().filename().string());
        EXPECT_TRUE(system_huge_page_sizes().contains(size_log2)) << entry.path();
        expected++;
    }
    EXPECT_EQ(system_huge_page_sizes().count, expected);
    EXPECT_EQ(&system_huge_page_sizes(), &system_huge_page_sizes());
}
