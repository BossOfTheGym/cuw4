#include "cuw4/sys/file.hpp"

#include <cerrno>
#include <string>

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common/temp_file.hpp"

using namespace cuw4;

namespace {
    void expect_content(std::string_view expected) {
        TempFile file{expected};
        FileContent content = read_file(file.path.c_str());
        ASSERT_TRUE(content);
        EXPECT_TRUE(content.text() == expected);
        content.release();
        EXPECT_FALSE(content);
        EXPECT_EQ(content.text(), "");
    }

    void expect_failure(const char* path, int expected_errno) {
        errno = 0;
        FileContent content = read_file(path);
        EXPECT_EQ(errno, expected_errno);
        EXPECT_FALSE(content);
        EXPECT_EQ(content.text(), "");
        content.release();
    }

    int next_descriptor() {
        int fd = open("/dev/null", O_RDONLY);
        close(fd);
        return fd;
    }
}

TEST(File, ReadsContent) {
    expect_content("some text\nwith lines\n");
    expect_content(std::string_view{"zero \0 inside", 13});
}

TEST(File, ReadsEmptyFile) {
    expect_content("");
}

TEST(File, ReadsWholePagesAndMore) {
    std::string text;
    while (text.size() < 1 << 20) {
        text += std::to_string(text.size()) + "\n";
    }
    for (uint64 size : {4095, 4096, 4097, 1 << 20}) {
        expect_content(std::string_view{text}.substr(0, size));
    }
}

TEST(File, MissingFile) {
    expect_failure("/nonexistent/file", ENOENT);
    expect_failure("", ENOENT);
}

TEST(File, NoPermission) {
    if (geteuid() == 0) {
        GTEST_SKIP() << "root can read everything";
    }
    TempFile file{"secret"};
    ASSERT_EQ(chmod(file.path.c_str(), 0), 0);
    expect_failure(file.path.c_str(), EACCES);
}

TEST(File, NotRegularFile) {
    expect_failure("/", EINVAL);
    expect_failure("/dev/zero", EINVAL);
}

TEST(File, PipeDoesNotBlock) {
    TempFile file{""};
    std::string path = file.path + "_pipe";
    ASSERT_EQ(mkfifo(path.c_str(), 0600), 0);
    expect_failure(path.c_str(), EINVAL);
    unlink(path.c_str());
}

TEST(File, FileBiggerThanAddressSpace) {
    int fd = memfd_create("cuw4_test", MFD_CLOEXEC);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(ftruncate(fd, off_t{1} << 60), 0);
    expect_failure(("/proc/self/fd/" + std::to_string(fd)).c_str(), ENOMEM);
    close(fd);
}

TEST(File, DescriptorsAreClosed) {
    int expected = next_descriptor();
    expect_content("text");
    expect_failure("/", EINVAL);
    EXPECT_EQ(next_descriptor(), expected);
}
