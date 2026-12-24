#include "cuw4/alloc/options.hpp"

#include <filesystem>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <stdlib.h>

#include "common/temp_file.hpp"

using namespace cuw4;

namespace {
    using Lines = std::vector<std::string>;

    std::string to_text(uint64 value) {
        return std::to_string(value);
    }

    std::string to_text(bool value) {
        return value ? "on" : "off";
    }

    std::string to_text(HeapSharing value) {
        return value == HeapSharing::Private ? "private" : "shared";
    }

    std::string to_line(std::string_view section, std::string_view key, std::string_view value) {
        return std::string{section} + "/" + std::string{key} + " = " + std::string{value};
    }

    // all options in the order of the config, "section/key = value"
    Lines dump(const AllocatorOptions& options) {
        Lines lines;
        visit_options(options, [&](std::string_view section, std::string_view key, const auto& field) {
            lines.push_back(to_line(section, key, to_text(field)));
        });
        return lines;
    }

    struct Loaded {
        AllocatorOptions options;
        std::string warnings;
    };

    Loaded capture(const std::function<AllocatorOptions()>& load) {
        testing::internal::CaptureStderr();
        AllocatorOptions options = load();
        return {options, testing::internal::GetCapturedStderr()};
    }

    Loaded parse(std::string_view text) {
        return capture([&] { return parse_options(text, "test.conf"); });
    }

    // the changed options are valid
    void expect_valid(std::string_view text, const std::function<void(AllocatorOptions&)>& change) {
        AllocatorOptions expected;
        change(expected);
        auto [options, warnings] = parse(text);
        EXPECT_EQ(dump(options), dump(expected)) << text;
        EXPECT_EQ(warnings, "") << text;
    }

    // the section falls back to the defaults, this is the only warning
    void expect_invalid(const std::string& section, const std::string& keys, const std::string& reason) {
        auto [options, warnings] = parse("[" + section + "]\n" + keys);
        EXPECT_EQ(dump(options), dump({})) << keys;
        EXPECT_EQ(
            warnings, "cuw4: warning: options: section [" + section + "] is replaced by its defaults: " + reason + "\n"
        ) << keys;
    }

    std::string repository_config() {
        return std::filesystem::path{__FILE__}.parent_path().parent_path() / "cuw4.conf";
    }
}

// the table in plan/DESIGN.md
TEST(Options, Defaults) {
    EXPECT_EQ(dump({}), (Lines{
        "allocator/heap_sharing = private",
        "allocator/max_threads = 1024",
        "allocator/size_cutoff_log2 = 14",
        "allocator/max_alignment_log2 = 12",
        "allocator/max_cached_size_log2 = 26",
        "reclaim/retired_period = 64",
        "reclaim/dead_period = 1024",
        "reclaim/max_arenas_per_reclaim = 64",
        "rca/region_size_log2 = 36",
        "rca/min_chunk_size_log2 = 21",
        "rca/max_chunk_size_log2 = 26",
        "rca/splits_log2 = 4",
        "rca/retain = off",
        "rca_huge/enabled = off",
        "rca_huge/page_size_log2 = 30",
        "rca_huge/region_size_log2 = 36",
        "rca_huge/min_chunk_size_log2 = 30",
        "rca_huge/max_chunk_size_log2 = 30",
        "rca_huge/splits_log2 = 0",
        "rca_huge/retain = on",
        "diagnostics/arena_shadow = off",
        "diagnostics/shadow_alloc_size_log2 = 6",
        "diagnostics/chunk_shadow = off",
    }));
    EXPECT_EQ(AllocatorOptions{}.rca.page_size_log2, 12u);
}

TEST(Options, DefaultsAreValid) {
    AllocatorOptions options;
    options.rca_huge.enabled = true;
    Loaded loaded = capture([&] { validate_options(options); return options; });
    EXPECT_EQ(loaded.warnings, "");
    EXPECT_TRUE(loaded.options.rca_huge.enabled);
}

TEST(Options, RepositoryConfigListsAllDefaults) {
    FileContent content = read_file(repository_config().c_str());
    ASSERT_TRUE(content);
    Lines lines;
    parse_config(content.text(), [&](const ConfigEntry& entry) {
        EXPECT_EQ(entry.error, nullptr) << "line " << entry.line;
        lines.push_back(to_line(entry.section, entry.key, entry.value));
    });
    content.release();
    EXPECT_EQ(lines, dump({}));
}

TEST(Options, EveryKeyIsParsed) {
    expect_valid(
        "[allocator]\nheap_sharing = shared\nmax_threads = 7\nsize_cutoff_log2 = 10\nmax_alignment_log2 = 16\n"
        "max_cached_size_log2 = 0\n"
        "[reclaim]\nretired_period = 1\ndead_period = 2\nmax_arenas_per_reclaim = 3\n"
        "[rca]\nregion_size_log2 = 30\nmin_chunk_size_log2 = 16\nmax_chunk_size_log2 = 22\nsplits_log2 = 3\nretain = on\n"
        "[rca_huge]\nenabled = on\npage_size_log2 = 21\nregion_size_log2 = 35\nmin_chunk_size_log2 = 25\n"
        "max_chunk_size_log2 = 28\nsplits_log2 = 1\nretain = off\n"
        "[diagnostics]\narena_shadow = on\nshadow_alloc_size_log2 = 4\nchunk_shadow = on\n",
        [](AllocatorOptions& options) {
            options.allocator = {HeapSharing::Shared, 7, 10, 16, 0};
            options.reclaim = {1, 2, 3};
            options.rca = {30, 16, 22, 3, 12, true};
            options.rca_huge = {true, {35, 25, 28, 1, 21, false}};
            options.diagnostics = {true, 4, true};
        }
    );
}

TEST(Options, MissingKeysKeepDefaults) {
    expect_valid("", [](AllocatorOptions&) {});
    expect_valid("[allocator]\nmax_threads = 5", [](AllocatorOptions& options) { options.allocator.max_threads = 5; });
}

TEST(Options, LastValueWins) {
    expect_valid("[allocator]\nmax_threads = 5\nmax_threads = 6", [](AllocatorOptions& options) {
        options.allocator.max_threads = 6;
    });
}

TEST(Options, BadValueKeepsDefault) {
    const char* lines[] = {
        "max_threads = ten", "max_threads = 10k", "max_threads = -1", "max_threads = +1", "max_threads = 0x10",
        "max_threads = 1.5", "max_threads = 1 2", "max_threads = 18446744073709551616", "heap_sharing = Shared",
        "heap_sharing = on", "heap_sharing = private # comment",
    };
    for (std::string line : lines) {
        auto [options, warnings] = parse("[allocator]\n\n" + line + "\nsize_cutoff_log2 = 13\n");
        AllocatorOptions expected;
        expected.allocator.size_cutoff_log2 = 13;
        EXPECT_EQ(dump(options), dump(expected)) << line;
        EXPECT_EQ(warnings, "cuw4: warning: test.conf:3: bad value: [allocator] " + line + "\n");
    }
    for (std::string line : {"retain = 1", "retain = true", "retain = ON"}) {
        auto [options, warnings] = parse("[rca]\n" + line);
        EXPECT_EQ(dump(options), dump({})) << line;
        EXPECT_EQ(warnings, "cuw4: warning: test.conf:2: bad value: [rca] " + line + "\n");
    }
}

TEST(Options, UnknownKeyIsIgnored) {
    auto [options, warnings] = parse("max_threads = 1\n[rca]\nmax_threads = 2\npage_size_log2 = 21\n[other]\nretain = on\n");
    EXPECT_EQ(dump(options), dump({}));
    EXPECT_EQ(options.rca.page_size_log2, 12u);
    EXPECT_EQ(
        warnings,
        "cuw4: warning: test.conf:1: unknown key: [] max_threads = 1\n"
        "cuw4: warning: test.conf:3: unknown key: [rca] max_threads = 2\n"
        "cuw4: warning: test.conf:4: unknown key: [rca] page_size_log2 = 21\n"
        "cuw4: warning: test.conf:6: unknown key: [other] retain = on\n"
    );
}

TEST(Options, MalformedLineIsIgnored) {
    auto [options, warnings] = parse("[allocator]\nmax_threads=1\n[rca\nretain = on\n");
    EXPECT_EQ(dump(options), dump({}));
    EXPECT_EQ(
        warnings,
        "cuw4: warning: test.conf:2: malformed line, expected key = value\n"
        "cuw4: warning: test.conf:3: malformed section header, expected [section]\n"
        "cuw4: warning: test.conf:4: unknown key: [] retain = on\n"
    );
}

TEST(Options, InvalidAllocatorSection) {
    std::string bad_threads = "max_threads is not in [1, 1048576]";
    expect_invalid("allocator", "heap_sharing = shared\nmax_threads = 0", bad_threads);
    expect_invalid("allocator", "max_threads = 1048577", bad_threads);
    std::string bad_cutoff = "size_cutoff_log2 is not in [4, min_chunk_size_log2]";
    expect_invalid("allocator", "size_cutoff_log2 = 3", bad_cutoff);
    expect_invalid("allocator", "size_cutoff_log2 = 22", bad_cutoff);
    std::string bad_alignment = "max_alignment_log2 is not in [4, min_chunk_size_log2]";
    expect_invalid("allocator", "max_alignment_log2 = 3", bad_alignment);
    expect_invalid("allocator", "max_alignment_log2 = 22", bad_alignment);
    expect_invalid("allocator", "max_cached_size_log2 = 31", "max_cached_size_log2 is greater than 30");
}

TEST(Options, InvalidReclaimSection) {
    for (std::string key : {"retired_period", "dead_period", "max_arenas_per_reclaim"}) {
        expect_invalid("reclaim", key + " = 0", "values must be positive");
    }
}

TEST(Options, InvalidDiagnosticsSection) {
    std::string reason = "shadow_alloc_size_log2 is not in [4, 14]";
    expect_invalid("diagnostics", "arena_shadow = on\nshadow_alloc_size_log2 = 3", reason);
    expect_invalid("diagnostics", "shadow_alloc_size_log2 = 15", reason);
}

TEST(Options, InvalidRcaSection) {
    std::string huge_value = std::to_string(std::numeric_limits<uint64>::max());
    for (std::string section : {"rca", "rca_huge"}) {
        std::string max_chunk = "max_chunk_size_log2 is greater than 30";
        expect_invalid(section, "retain = on\nmax_chunk_size_log2 = 31", max_chunk);
        expect_invalid(section, "max_chunk_size_log2 = " + huge_value, max_chunk);
        expect_invalid(section, "min_chunk_size_log2 = 13", "min_chunk_size_log2 is less than 14");
        expect_invalid(
            section, "min_chunk_size_log2 = 15\nmax_chunk_size_log2 = 20",
            "max_chunk_size_log2 is less than 21, step-split bins need it"
        );
        std::string order = "min_chunk_size_log2 is greater than max_chunk_size_log2";
        expect_invalid(section, "min_chunk_size_log2 = 25\nmax_chunk_size_log2 = 24", order);
        expect_invalid(section, "min_chunk_size_log2 = " + huge_value, order);
        expect_invalid(
            section, "min_chunk_size_log2 = 18\nmax_chunk_size_log2 = 26", "there are more than 8 chunk sizes"
        );
        expect_invalid(section, "splits_log2 = 5", "splits_log2 is greater than 4");
        expect_invalid(section, "splits_log2 = " + huge_value, "splits_log2 is greater than 4");
        expect_invalid(section, "region_size_log2 = 43", "region_size_log2 is greater than 42");
        expect_invalid(
            section, "region_size_log2 = 29",
            "region_size_log2 is less than max_chunk_size_log2 + splits_log2, some splits have no chunks"
        );
    }
    expect_invalid("rca_huge", "page_size_log2 = 11", "page_size_log2 is less than 12");
    expect_invalid(
        "rca_huge", "enabled = on\nmin_chunk_size_log2 = 29", "page_size_log2 is greater than min_chunk_size_log2"
    );
}

TEST(Options, LimitsAreInclusive) {
    expect_valid(
        "[allocator]\nmax_threads = 1048576\nsize_cutoff_log2 = 21\nmax_alignment_log2 = 21\nmax_cached_size_log2 = 30\n"
        "[rca]\nregion_size_log2 = 30\n[diagnostics]\nshadow_alloc_size_log2 = 14",
        [](AllocatorOptions& options) {
            options.allocator = {HeapSharing::Private, 1 << 20, 21, 21, 30};
            options.rca.region_size_log2 = 30;
            options.diagnostics.shadow_alloc_size_log2 = 14;
        }
    );
    expect_valid(
        "[allocator]\nmax_threads = 1\nsize_cutoff_log2 = 4\nmax_alignment_log2 = 4\nmax_cached_size_log2 = 0\n"
        "[rca]\nregion_size_log2 = 42\nmin_chunk_size_log2 = 14\nmax_chunk_size_log2 = 21\n",
        [](AllocatorOptions& options) {
            options.allocator = {HeapSharing::Private, 1, 4, 4, 0};
            options.rca = {42, 14, 21, 4, 12, false};
        }
    );
}

TEST(Options, OtherSectionsSurviveInvalidOne) {
    auto [options, warnings] = parse("[rca]\nsplits_log2 = 9\n[allocator]\nmax_threads = 5\n[rca_huge]\nenabled = on\n");
    AllocatorOptions expected;
    expected.allocator.max_threads = 5;
    expected.rca_huge.enabled = true;
    EXPECT_EQ(dump(options), dump(expected));
    EXPECT_NE(warnings, "");
}

TEST(Options, AlignmentAndCutoffDependOnFinalChunkSizes) {
    // invalid with the given [rca], valid with the defaults which replace it
    std::string allocator = "[allocator]\nmax_alignment_log2 = 20\n";
    auto [options, warnings] = parse(allocator + "[rca]\nmin_chunk_size_log2 = 16\nmax_chunk_size_log2 = 31\n");
    EXPECT_EQ(options.allocator.max_alignment_log2, 20u);
    EXPECT_EQ(options.rca.min_chunk_size_log2, 21u);

    // the second rca matters only if it is enabled
    std::string rca_huge = "[rca_huge]\npage_size_log2 = 12\nmin_chunk_size_log2 = 16\nmax_chunk_size_log2 = 21\n";
    EXPECT_EQ(parse(allocator + rca_huge).options.allocator.max_alignment_log2, 20u);
    Loaded enabled = parse(allocator + rca_huge + "enabled = on\n");
    EXPECT_EQ(enabled.options.allocator.max_alignment_log2, 12u);
    EXPECT_TRUE(enabled.options.rca_huge.enabled);
    EXPECT_NE(enabled.warnings.find("section [allocator]"), std::string::npos);
}

TEST(Options, LoadsFile) {
    TempFile file{"[allocator]\nmax_threads = 5\nbad = 1\n"};
    auto [options, warnings] = capture([&] { return load_options(file.path.c_str()); });
    EXPECT_EQ(options.allocator.max_threads, 5u);
    EXPECT_EQ(warnings, "cuw4: warning: " + file.path + ":3: unknown key: [allocator] bad = 1\n");
}

TEST(Options, LoadsRepositoryConfig) {
    auto [options, warnings] = capture([] { return load_options(repository_config().c_str()); });
    EXPECT_EQ(dump(options), dump({}));
    EXPECT_EQ(warnings, "");
}

TEST(Options, UnreadableFile) {
    auto [options, warnings] = capture([] { return load_options("/nonexistent/cuw4.conf"); });
    EXPECT_EQ(dump(options), dump({}));
    EXPECT_EQ(warnings, "cuw4: warning: options: defaults are used, cannot read /nonexistent/cuw4.conf, errno 2\n");
}

TEST(Options, Environment) {
    TempFile file{"[allocator]\nmax_threads = 5\n"};
    ASSERT_EQ(setenv(conf_config_variable, file.path.c_str(), 1), 0);
    Loaded loaded = capture(load_options_from_environment);
    ASSERT_EQ(unsetenv(conf_config_variable), 0);
    EXPECT_EQ(loaded.options.allocator.max_threads, 5u);
    EXPECT_EQ(loaded.warnings, "");

    loaded = capture(load_options_from_environment);
    EXPECT_EQ(dump(loaded.options), dump({}));
    EXPECT_EQ(loaded.warnings, "");
}
