#include "cuw4/base/raw_io.hpp"

#include <cerrno>
#include <limits>
#include <string>
#include <thread>

#include <fcntl.h>
#include <gtest/gtest.h>
#include <pthread.h>
#include <unistd.h>

using namespace cuw4;

TEST(RawMessage, AppendsText) {
    RawMessage message;
    EXPECT_EQ(message.text(), "");
    message.append("literal ").append(std::string_view{"view"}).append("");
    EXPECT_EQ(message.text(), "literal view");
}

TEST(RawMessage, AppendsNumbers) {
    RawMessage message;
    message.append(uint64{0}).append(" ").append(std::numeric_limits<uint64>::max());
    message.append(" ").append_hex(0).append(" ").append_hex(std::numeric_limits<uint64>::max());
    EXPECT_EQ(message.text(), "0 18446744073709551615 0x0 0xffffffffffffffff");
}

TEST(RawMessage, AppendsPointers) {
    int* ptr = (int*)0xabc0;
    RawMessage message;
    message.append(ptr).append(" ").append((const void*)nullptr);
    EXPECT_EQ(message.text(), "0xabc0 0x0");
}

TEST(RawMessage, TruncatesOnOverflow) {
    std::string text(RawMessage::capacity - 2, 'a');
    RawMessage message;
    message.append(text).append("bcd");
    EXPECT_EQ(message.text(), text + "bc");
    message.append("e").append(uint64{1}).append_hex(1);
    EXPECT_EQ(message.text(), text + "bc");
}

TEST(RawMessage, WritesToDescriptor) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    RawMessage message;
    message.append("some text");
    EXPECT_TRUE(message.write_to(fds[1]));
    close(fds[1]);

    char buffer[64];
    ssize_t size = read(fds[0], buffer, sizeof(buffer));
    close(fds[0]);
    ASSERT_GT(size, 0);
    EXPECT_EQ(std::string_view(buffer, size), "some text");
}

TEST(RawMessage, WriteFailurePreservesErrno) {
    RawMessage message;
    message.append("some text");
    errno = ENOENT;
    EXPECT_FALSE(message.write_to(-1));
    EXPECT_EQ(errno, ENOENT);
}

// A failed check must abort the program even if the thread is being cancelled.
TEST(RawMessage, WriteIsNotCancellationPoint) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    bool written = false;
    std::thread{[&] {
        pthread_cancel(pthread_self());
        RawMessage message;
        message.append("some text");
        written = message.write_to(fds[1]);
        // the request is still there
        pthread_testcancel();
        written = false;
    }}.join();
    EXPECT_TRUE(written);
    close(fds[0]);
    close(fds[1]);
}

TEST(RawMessage, IncompleteWriteIsFailure) {
    int fds[2];
    ASSERT_EQ(pipe2(fds, O_NONBLOCK), 0);
    char byte = 0;
    while (write(fds[1], &byte, 1) == 1) {}

    RawMessage message;
    message.append("some text");
    EXPECT_FALSE(message.write_to(fds[1]));
    close(fds[0]);
    close(fds[1]);
}
