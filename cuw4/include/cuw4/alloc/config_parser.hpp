#pragma once

// Parser of config files. It knows nothing about the meaning of sections and keys.
//
// * a line is "[section]" or "key = value", spaces around the line are ignored
// * there is at least one space on both sides of "=", the value is the rest of the line
// * blank lines and lines that start with "#" are ignored, there are no comments at the end of a line

#include <string_view>

#include "cuw4/base/typedefs.hpp"

namespace cuw4 {
    // Views point to the parsed text.
    struct ConfigEntry {
        std::string_view section; // empty if there is no valid section header above
        std::string_view key;
        std::string_view value;
        uint64 line{};            // starts with 1
        const char* error{};      // not null if the line is malformed, there is no key and value then
    };

    // Calls handler(const ConfigEntry&) for every "key = value" and for every malformed line, in the order of lines.
    template<class Handler>
    void parse_config(std::string_view text, Handler&& handler);
}

#include "cuw4/alloc/config_parser.impl.hpp"
