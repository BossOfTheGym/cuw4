#include "cuw4/base/raw_message.hpp"

#include <limits>
#include <string>

#include <gtest/gtest.h>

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
