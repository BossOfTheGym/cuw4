#pragma once

// Output that never allocates: a message is built in a fixed buffer and written with write(2).

#include <string_view>

#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    // Whatever does not fit into the buffer is dropped.
    struct RawMessage {
        static constexpr uint64 capacity = 1024;

        RawMessage& append(std::string_view text);
        // without this overload a string literal would be printed as a pointer
        RawMessage& append(const char* text);
        RawMessage& append(uint64 value);
        RawMessage& append_hex(uint64 value);
        RawMessage& append(const void* ptr);

        std::string_view text() const;

        // Preserves errno. Returns false if the message was not written completely.
        bool write_to(int fd) const;

        uint64 size{};
        char buffer[capacity];
    };
}

#include "cuw4/base/raw_io.impl.hpp"
