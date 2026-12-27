#pragma once

#include <charconv>
#include <cstring>

#include "cuw4/base/raw_message.hpp"

namespace cuw4 {
    inline RawMessage& RawMessage::append(std::string_view text) {
        uint64 length = text.size() < capacity - size ? text.size() : capacity - size;
        if (length) {
            std::memcpy(buffer + size, text.data(), length);
            size += length;
        }
        return *this;
    }

    inline RawMessage& RawMessage::append(const char* text) {
        return append(std::string_view{text});
    }

    inline RawMessage& RawMessage::append(uint64 value) {
        char digits[20];
        char* end = std::to_chars(digits, digits + sizeof(digits), value).ptr;
        return append(std::string_view{digits, end});
    }

    inline RawMessage& RawMessage::append_hex(uint64 value) {
        char digits[16];
        char* end = std::to_chars(digits, digits + sizeof(digits), value, 16).ptr;
        return append("0x").append(std::string_view{digits, end});
    }

    inline RawMessage& RawMessage::append(const void* ptr) {
        return append_hex((uint64)ptr);
    }

    inline std::string_view RawMessage::text() const {
        return {buffer, size};
    }
}
