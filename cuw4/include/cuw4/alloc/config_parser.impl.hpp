#pragma once

#include <algorithm>

#include "cuw4/alloc/config_parser.hpp"

namespace cuw4 {
    inline constexpr std::string_view config_spaces_ = " \t\r\v\f";

    inline std::string_view trim_config_(std::string_view text) {
        text.remove_prefix(std::min(text.find_first_not_of(config_spaces_), text.size()));
        text.remove_suffix(text.size() - (text.find_last_not_of(config_spaces_) + 1));
        return text;
    }

    // Returns the text before the first separator and leaves the text after it.
    inline std::string_view split_config_(std::string_view& text, std::string_view separators) {
        std::string_view head = text.substr(0, text.find_first_of(separators));
        text.remove_prefix(std::min(head.size() + 1, text.size()));
        return head;
    }

    // returns an empty view if the line is malformed
    inline std::string_view parse_section_(std::string_view line) {
        if (line.find(']') != line.size() - 1) {
            return {};
        }
        return trim_config_(line.substr(1, line.size() - 2));
    }

    // returns false if the line is malformed
    inline bool parse_key_value_(std::string_view line, ConfigEntry& entry) {
        std::string_view key = split_config_(line, config_spaces_);
        line = trim_config_(line);
        // the line has no spaces at its end, so there is a value if anything follows "="
        if (split_config_(line, config_spaces_) != "=" || line.empty()) {
            return false;
        }
        entry.key = key;
        entry.value = trim_config_(line);
        return true;
    }

    template<class Handler>
    void parse_config(std::string_view text, Handler&& handler) {
        std::string_view section;
        for (uint64 number = 1; !text.empty(); number++) {
            std::string_view line = trim_config_(split_config_(text, "\n"));
            if (line.empty() || line.front() == '#') {
                continue;
            }

            ConfigEntry entry{.section = section, .key = {}, .value = {}, .line = number};
            if (line.front() == '[') {
                // keys below a malformed header must not get into the previous section
                section = parse_section_(line);
                if (!section.empty()) {
                    continue;
                }
                entry.section = {};
                entry.error = "malformed section header, expected [section]";
            } else if (!parse_key_value_(line, entry)) {
                entry.error = "malformed line, expected key = value";
            }
            handler((const ConfigEntry&)entry);
        }
    }
}
