#include "cuw4/alloc/config_parser.hpp"

#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace cuw4;

namespace {
    // "line: section/key=value" or "line: section/error"
    std::vector<std::string> parse(std::string_view text) {
        std::vector<std::string> result;
        parse_config(text, [&](const ConfigEntry& entry) {
            std::string line = std::to_string(entry.line) + ": " + std::string{entry.section} + "/";
            if (entry.error) {
                EXPECT_EQ(entry.key, "");
                EXPECT_EQ(entry.value, "");
                line += std::string_view{entry.error}.starts_with("malformed") ? "error" : entry.error;
            } else {
                line += std::string{entry.key} + "=" + std::string{entry.value};
            }
            result.push_back(line);
        });
        return result;
    }

    using Lines = std::vector<std::string>;
}

TEST(ConfigParser, SectionsAndKeys) {
    EXPECT_EQ(
        parse("[first]\na = 1\nb = two\n[second]\na = 3\n[first]\nc = 4\n"),
        (Lines{"2: first/a=1", "3: first/b=two", "5: second/a=3", "7: first/c=4"})
    );
}

TEST(ConfigParser, NothingToParse) {
    EXPECT_EQ(parse(""), Lines{});
    EXPECT_EQ(parse(std::string_view{}), Lines{});
    EXPECT_EQ(parse("\n"), Lines{});
    EXPECT_EQ(parse(" \t \n\n\r\n"), Lines{});
    EXPECT_EQ(parse("[section]"), Lines{});
}

TEST(ConfigParser, CommentsAndBlankLines) {
    EXPECT_EQ(parse("# a = 1\n\n[s]\n  # [other]\n#\n#b = 2\na = 1\n"), (Lines{"7: s/a=1"}));
}

TEST(ConfigParser, CommentAfterValueBelongsToValue) {
    EXPECT_EQ(parse("[s]\na = 1 # one"), (Lines{"2: s/a=1 # one"}));
}

TEST(ConfigParser, LastLineWithoutNewline) {
    EXPECT_EQ(parse("[s]\na = 1"), (Lines{"2: s/a=1"}));
}

TEST(ConfigParser, SpacesAreTrimmed) {
    EXPECT_EQ(parse("  [ s ]\t\r\n\ta \t =\t  1  \r\n"), (Lines{"2: s/a=1"}));
    EXPECT_EQ(parse("[s]\nkey = several  words = ok "), (Lines{"2: s/key=several  words = ok"}));
}

TEST(ConfigParser, KeyBeforeAnySection) {
    EXPECT_EQ(parse("a = 1\n[s]\n"), (Lines{"1: /a=1"}));
}

TEST(ConfigParser, MalformedKeyValue) {
    for (const char* line : {"a", "a=1", "a= 1", "a =1", "a =", "a = ", "=", "= 1", "a b = 1", "a == 1", "]", "s]"}) {
        EXPECT_EQ(parse(std::string{"[s]\n"} + line + "\nb = 2"), (Lines{"2: s/error", "3: s/b=2"})) << line;
    }
}

TEST(ConfigParser, MalformedSectionEndsPreviousOne) {
    for (const char* line : {"[", "[]", "[ ]", "[t", "[t] x", "[t]]", "[t] [u]", "[t] # comment"}) {
        EXPECT_EQ(
            parse(std::string{"[s]\na = 1\n"} + line + "\nb = 2\n[v]\nc = 3"),
            (Lines{"2: s/a=1", "3: /error", "4: /b=2", "6: v/c=3"})
        ) << line;
    }
}

TEST(ConfigParser, BinaryGarbage) {
    std::string text;
    for (int i = 0; i < 1 << 16; i++) {
        text += (char)(i * 2654435761u >> 24);
    }
    uint64 last_line = 0;
    parse_config(text, [&](const ConfigEntry& entry) {
        EXPECT_GT(entry.line, last_line);
        EXPECT_TRUE(entry.error || (!entry.key.empty() && !entry.value.empty()));
        last_line = entry.line;
    });
    EXPECT_GT(last_line, 0u);
}
