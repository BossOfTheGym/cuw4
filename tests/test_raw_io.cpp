#include "cuw4/base/raw_io.hpp"

#include <cerrno>
#include <string_view>
#include <thread>

#include <fcntl.h>
#include <gtest/gtest.h>
#include <pthread.h>
#include <unistd.h>

using namespace cuw4;

TEST(RawIo, WritesToDescriptor) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    EXPECT_TRUE(write_text(fds[1], "some text"));
    close(fds[1]);

    char buffer[64];
    ssize_t size = read(fds[0], buffer, sizeof(buffer));
    close(fds[0]);
    ASSERT_GT(size, 0);
    EXPECT_EQ(std::string_view(buffer, size), "some text");
}

TEST(RawIo, FailurePreservesErrno) {
    errno = ENOENT;
    EXPECT_FALSE(write_text(-1, "some text"));
    EXPECT_EQ(errno, ENOENT);
}

// A failed check must abort the program even if the thread is being cancelled.
TEST(RawIo, WriteIsNotCancellationPoint) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    bool written = false;
    std::thread{[&] {
        pthread_cancel(pthread_self());
        written = write_text(fds[1], "some text");
        // the request is still there
        pthread_testcancel();
        written = false;
    }}.join();
    EXPECT_TRUE(written);
    close(fds[0]);
    close(fds[1]);
}

TEST(RawIo, IncompleteWriteIsFailure) {
    int fds[2];
    ASSERT_EQ(pipe2(fds, O_NONBLOCK), 0);
    char byte = 0;
    while (write(fds[1], &byte, 1) == 1) {}

    EXPECT_FALSE(write_text(fds[1], "some text"));
    close(fds[0]);
    close(fds[1]);
}
