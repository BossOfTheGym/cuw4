#include "cuw4/alloc/options.hpp"

#include <algorithm>
#include <functional>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <stdlib.h>

#include "common/build_config.hpp"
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

    // all keys of the file, "section/key = value"
    Lines read_config(const std::string& path) {
        FileContent content = read_file(path.c_str());
        EXPECT_TRUE(content);
        Lines lines;
        parse_config(content.text(), [&](const ConfigEntry& entry) {
            EXPECT_EQ(entry.error, nullptr) << "line " << entry.line;
            lines.push_back(to_line(entry.section, entry.key, entry.value));
        });
        content.release();
        return lines;
    }

    // the table in plan/DESIGN.md
    const Lines standard_defaults{
        "allocator/heap_sharing = private",
        "allocator/max_threads = 1024",
        "allocator/size_cutoff_log2 = 14",
        "allocator/max_alignment_log2 = 12",
        "allocator/cache_size_log2 = 26",
        "allocator/max_cached_chunk_size_log2 = 30",
        "reclaim/retired_period = 256",
        "reclaim/dead_period = 1024",
        "reclaim/max_arenas_per_reclaim = 64",
        "rca/region_size_log2 = 36",
        "rca/min_chunk_size_log2 = 21",
        "rca/max_chunk_size_log2 = 26",
        "rca/splits_log2 = 4",
        "rca/retain = off",
        "rca/region_cache_size_log2 = 24",
        "rca_huge/enabled = off",
        "rca_huge/page_size_log2 = 30",
        "rca_huge/region_size_log2 = 36",
        "rca_huge/min_chunk_size_log2 = 30",
        "rca_huge/max_chunk_size_log2 = 30",
        "rca_huge/splits_log2 = 0",
        "rca_huge/retain = on",
        "pool/max_size_log2 = 18",
        "pool/segment_size_log2 = 18",
        "segment_arena/max_size_log2 = 15",
        "segment_arena/segment_size_log2 = 16",
        "diagnostics/alloc_shadow = off",
        "diagnostics/chunk_shadow = off",
    };

    // "rca/retain = off" becomes "rca/retain = on" if the library is built with -DCUW4_RCA_RETAIN=on
    std::string with_build_config(const std::string& line) {
        size_t equals = line.find(" = ");
        std::string name = "CUW4_" + line.substr(0, equals);
        std::ranges::transform(name, name.begin(), [](char c) { return c == '/' ? '_' : (char)std::toupper(c); });
        std::string value = build_config_value(name, line.substr(equals + 3));
        std::ranges::transform(value, value.begin(), [](char c) { return (char)std::tolower(c); }); // ON is allowed in cmake
        return line.substr(0, equals) + " = " + value;
    }
}

TEST(Options, Defaults) {
    Lines expected;
    std::ranges::transform(standard_defaults, std::back_inserter(expected), with_build_config);
    EXPECT_EQ(dump({}), expected);
    EXPECT_EQ(AllocatorOptions{}.rca.page_size_log2, 12u);
}

TEST(Options, TunableConstants) {
    auto expect = [](std::string_view name, auto value, std::string_view standard) {
        std::ostringstream text;
        text << value;
        EXPECT_EQ(text.str(), build_config_value(name, std::string{standard})) << name;
    };
    expect("CUW4_CONFIG_VARIABLE", conf_config_variable, "CUW4_CONFIG");
    expect("CUW4_MIN_CHUNK_SIZE_LOG2", conf_min_chunk_size_log2, "14");
    expect("CUW4_MAX_REGION_SIZE_LOG2", conf_max_region_size_log2, "42");
    expect("CUW4_ARENA_LIST_PROBES", conf_arena_list_probes, "4");
    expect("CUW4_CHUNK_SHARE_LOG2", conf_chunk_share_log2, "6");
    expect("CUW4_GRAVEYARD_SLOTS", conf_graveyard_slots, "16");
}

TEST(Options, DefaultsAreValid) {
    AllocatorOptions options;
    options.rca_huge.enabled = true;
    Loaded loaded = capture([&] { validate_options(options); return options; });
    EXPECT_EQ(loaded.warnings, "");
    EXPECT_TRUE(loaded.options.rca_huge.enabled);
}

TEST(Options, ConfigFilesListAllDefaults) {
    EXPECT_EQ(read_config(repository_config()), standard_defaults);
    EXPECT_EQ(read_config(CUW4_TEST_INSTALLED_CONF), dump({}));
}

TEST(Options, EveryKeyIsParsed) {
    expect_valid(
        "[allocator]\nheap_sharing = shared\nmax_threads = 7\nsize_cutoff_log2 = 10\nmax_alignment_log2 = 16\n"
        "cache_size_log2 = 0\nmax_cached_chunk_size_log2 = 20\n"
        "[reclaim]\nretired_period = 1\ndead_period = 2\nmax_arenas_per_reclaim = 3\n"
        "[rca]\nregion_size_log2 = 30\nmin_chunk_size_log2 = 16\nmax_chunk_size_log2 = 22\nsplits_log2 = 3\nretain = on\nregion_cache_size_log2 = 0\n"
        "[rca_huge]\nenabled = on\npage_size_log2 = 21\nregion_size_log2 = 35\nmin_chunk_size_log2 = 25\n"
        "max_chunk_size_log2 = 28\nsplits_log2 = 1\nretain = off\n"
        "[pool]\nmax_size_log2 = 14\nsegment_size_log2 = 16\n"
        "[segment_arena]\nmax_size_log2 = 11\nsegment_size_log2 = 16\n"
        "[diagnostics]\nalloc_shadow = on\nchunk_shadow = on\n",
        [](AllocatorOptions& options) {
            options.allocator = {HeapSharing::Shared, 7, 10, 16, 0, 20};
            options.reclaim = {1, 2, 3};
            options.rca = {30, 16, 22, 3, 12, true, 0};
            options.rca_huge = {true, {35, 25, 28, 1, 21, false}};
            options.pool = {14, 16};
            options.segment_arena = {11, 16};
            options.diagnostics = {true, true};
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
    std::string bad_cutoff = "size_cutoff_log2 is not in [5, min_chunk_size_log2]";
    expect_invalid("allocator", "size_cutoff_log2 = 4", bad_cutoff);
    expect_invalid("allocator", "size_cutoff_log2 = 22", bad_cutoff);
    std::string bad_alignment = "max_alignment_log2 is not in [5, min_chunk_size_log2]";
    expect_invalid("allocator", "max_alignment_log2 = 4", bad_alignment);
    expect_invalid("allocator", "max_alignment_log2 = 22", bad_alignment);
    expect_invalid("allocator", "cache_size_log2 = 31", "cache_size_log2 is greater than 30");
    expect_invalid("allocator", "max_cached_chunk_size_log2 = 31", "max_cached_chunk_size_log2 is greater than 30");
    expect_invalid("rca", "region_cache_size_log2 = 31", "region_cache_size_log2 is greater than 30");
}

TEST(Options, InvalidReclaimSection) {
    for (std::string key : {"retired_period", "dead_period", "max_arenas_per_reclaim"}) {
        expect_invalid("reclaim", key + " = 0", "values must be positive");
    }
}

TEST(Options, InvalidRcaSection) {
    std::string huge_value = std::to_string(std::numeric_limits<uint64>::max());
    for (std::string section : {"rca", "rca_huge"}) {
        std::string max_chunk = "max_chunk_size_log2 is greater than 30";
        expect_invalid(section, "retain = on\nmax_chunk_size_log2 = 31", max_chunk);
        expect_invalid(section, "max_chunk_size_log2 = " + huge_value, max_chunk);
        expect_invalid(
            section, "min_chunk_size_log2 = " + to_text(conf_min_chunk_size_log2 - 1),
            "min_chunk_size_log2 is less than " + to_text(conf_min_chunk_size_log2)
        );
        expect_invalid(
            section, "min_chunk_size_log2 = 20\nmax_chunk_size_log2 = 20",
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
        expect_invalid(
            section, "region_size_log2 = " + to_text(conf_max_region_size_log2 + 1),
            "region_size_log2 is greater than " + to_text(conf_max_region_size_log2)
        );
        expect_invalid(
            section, "region_size_log2 = 30\nmin_chunk_size_log2 = 30\nmax_chunk_size_log2 = 30\nsplits_log2 = 1",
            "region_size_log2 is less than max_chunk_size_log2 + splits_log2, some splits have no chunks"
        );
    }
    expect_invalid("rca_huge", "page_size_log2 = 11", "page_size_log2 is less than 12");
    expect_invalid(
        "rca_huge", "enabled = on\npage_size_log2 = 30\nmin_chunk_size_log2 = 29\nmax_chunk_size_log2 = 30",
        "page_size_log2 is greater than min_chunk_size_log2"
    );
}

// Every section that [pool] and [segment_arena] depend on, so the defaults of these two are valid and replace them.
static const std::string sections_before_segments = "[allocator]\nsize_cutoff_log2 = 12\nmax_alignment_log2 = 12\n"
    "[rca]\nregion_size_log2 = 30\nmin_chunk_size_log2 = 21\nmax_chunk_size_log2 = 26\nsplits_log2 = 4\n";

static void expect_section_replaced(const std::string& section, const std::string& keys, const std::string& reason) {
    auto [options, warnings] = parse(sections_before_segments + "[" + section + "]\n" + keys);
    EXPECT_EQ(dump(options), dump(parse(sections_before_segments).options)) << keys;
    EXPECT_EQ(warnings, "cuw4: warning: options: section [" + section + "] is replaced by its defaults: " + reason + "\n") << keys;
}

TEST(Options, InvalidPoolSection) {
    const std::string others = sections_before_segments + "[pool]\n";
    auto expect_replaced = [&](const std::string& keys, const std::string& reason) { expect_section_replaced("pool", keys, reason); };
    const std::string huge_value = to_text(std::numeric_limits<uint64>::max());
    for (std::string value : {"1", "4", "21", huge_value.c_str()}) {
        expect_replaced("max_size_log2 = " + value, "max_size_log2 is neither 0 nor in [5, 20]");
    }
    expect_replaced("segment_size_log2 = 31", "segment_size_log2 is greater than 30");
    expect_replaced("segment_size_log2 = " + huge_value, "segment_size_log2 is greater than 30");
    expect_replaced("max_size_log2 = 15\nsegment_size_log2 = 14", "segment_size_log2 is less than max_size_log2");
    expect_replaced(
        "max_size_log2 = 10\nsegment_size_log2 = 11",
        "segment_size_log2 is less than max_alignment_log2 of [allocator]"
    );
    expect_replaced("segment_size_log2 = 22", "segment_size_log2 is greater than min_chunk_size_log2 of [rca]");
    EXPECT_EQ(parse(others + "max_size_log2 = 20\nsegment_size_log2 = 21").warnings, "");
    EXPECT_EQ(parse(others + "max_size_log2 = 20\nsegment_size_log2 = 20").warnings, "");
}

TEST(Options, InvalidSegmentArenaSection) {
    const std::string others = sections_before_segments + "[segment_arena]\n";
    auto expect_replaced = [&](const std::string& keys, const std::string& reason) {
        expect_section_replaced("segment_arena", keys, reason);
    };
    const std::string huge_value = to_text(std::numeric_limits<uint64>::max());
    for (std::string value : {"8", "31", huge_value.c_str()}) {
        expect_replaced("max_size_log2 = 5\nsegment_size_log2 = " + value, "segment_size_log2 is not in [9, 30]");
    }
    for (std::string value : {"1", "4"}) {
        expect_replaced("max_size_log2 = " + value, "max_size_log2 is neither 0 nor at least 5");
    }
    for (std::string value : {"16", "17", huge_value.c_str()}) {
        expect_replaced(
            "max_size_log2 = " + value + "\nsegment_size_log2 = 16",
            "max_size_log2 is not less than segment_size_log2, an arena serves at most a half of its segment"
        );
    }
    expect_replaced(
        "max_size_log2 = 10\nsegment_size_log2 = 11",
        "segment_size_log2 is less than max_alignment_log2 of [allocator]"
    );
    expect_replaced("segment_size_log2 = 22", "segment_size_log2 is greater than min_chunk_size_log2 of [rca]");
    EXPECT_EQ(parse(others + "max_size_log2 = 20\nsegment_size_log2 = 21").warnings, "");
    EXPECT_EQ(parse(others + "max_size_log2 = 11\nsegment_size_log2 = 12").warnings, "");
}

// The user may know nothing about pools: the reason may be in another section. Arenas in segments are off, so there is only one warning.
TEST(Options, PoolsAreTurnedOffIfDefaultsDoNotFit) {
    const std::string no_arenas = "[segment_arena]\nmax_size_log2 = 0\n";
    const uint64 segment_size_log2 = AllocatorOptions{}.pool.segment_size_log2;
    const std::string small_segment = "segment_size_log2 is less than max_alignment_log2 of [allocator]";
    const std::string big_segment = "segment_size_log2 is greater than min_chunk_size_log2 of [rca]";
    const std::string great_alignment = "[allocator]\nmax_alignment_log2 = " + to_text(segment_size_log2 + 1) + "\n";
    const std::string small_chunks = "[rca]\nmin_chunk_size_log2 = " + to_text(segment_size_log2 - 1) + "\nmax_chunk_size_log2 = 22\n";
    auto expect_off = [&](const std::string& text, const std::string& reason) {
        auto [options, warnings] = parse(no_arenas + text);
        EXPECT_FALSE(options.pool.enabled()) << text;
        EXPECT_EQ(warnings, "cuw4: warning: options: pools are turned off: " + reason + "\n") << text;
        // the allocator validates options once more
        EXPECT_EQ(capture([&] { validate_options(options); return options; }).warnings, "") << text;
    };
    expect_off(great_alignment, small_segment);
    expect_off(small_chunks, big_segment);
    expect_off(small_chunks + "[pool]\nmax_size_log2 = 21\n", "max_size_log2 is neither 0 nor in [5, 20]");
    // handles are in the only segment of a chunk
    const std::string whole_chunk = to_text(segment_size_log2 - 1);
    expect_off(
        small_chunks + "[pool]\nmax_size_log2 = " + whole_chunk + "\nsegment_size_log2 = " + whole_chunk + "\n",
        "the smallest chunk of [rca] has no room for the greatest size of [pool] behind the handles of segments"
    );

    // the rest of the section does not matter if there are no pools
    const std::string off = "[pool]\nmax_size_log2 = 0\nsegment_size_log2 = 99\n";
    for (const std::string& other : {great_alignment, small_chunks}) {
        EXPECT_EQ(parse(no_arenas + other + off).warnings, "");
        EXPECT_FALSE(parse(no_arenas + other + off).options.pool.enabled());
    }
}

// Same for arenas in segments.
TEST(Options, SegmentArenasAreTurnedOffIfDefaultsDoNotFit) {
    const std::string no_pools = "[pool]\nmax_size_log2 = 0\n";
    const uint64 segment_size_log2 = AllocatorOptions{}.segment_arena.segment_size_log2;
    const std::string great_alignment = "[allocator]\nmax_alignment_log2 = " + to_text(segment_size_log2 + 1) + "\n";
    const std::string small_chunks = "[rca]\nmin_chunk_size_log2 = " + to_text(segment_size_log2 - 1) + "\nmax_chunk_size_log2 = 21\n";
    auto expect_off = [&](const std::string& text, const std::string& reason) {
        auto [options, warnings] = parse(no_pools + text);
        EXPECT_FALSE(options.segment_arena.enabled()) << text;
        EXPECT_EQ(warnings, "cuw4: warning: options: arenas in segments are turned off: " + reason + "\n") << text;
        EXPECT_EQ(capture([&] { validate_options(options); return options; }).warnings, "") << text;
    };
    expect_off(great_alignment, "segment_size_log2 is less than max_alignment_log2 of [allocator]");
    expect_off(small_chunks, "segment_size_log2 is greater than min_chunk_size_log2 of [rca]");
    const std::string off = "[segment_arena]\nmax_size_log2 = 0\nsegment_size_log2 = 99\n";
    for (const std::string& other : {great_alignment, small_chunks}) {
        EXPECT_EQ(parse(no_pools + other + off).warnings, "");
        EXPECT_FALSE(parse(no_pools + other + off).options.segment_arena.enabled());
    }
}

TEST(Options, LimitsAreInclusive) {
    expect_valid(
        "[allocator]\nheap_sharing = private\nmax_threads = 1048576\nsize_cutoff_log2 = 21\nmax_alignment_log2 = 21\n"
        "cache_size_log2 = 30\nmax_cached_chunk_size_log2 = 30\n"
        "[rca]\nregion_size_log2 = 30\nmin_chunk_size_log2 = 21\nmax_chunk_size_log2 = 26\nsplits_log2 = 4\nretain = on\n"
        "region_cache_size_log2 = 30\n"
        "[pool]\nmax_size_log2 = 20\nsegment_size_log2 = 21\n"
        "[segment_arena]\nmax_size_log2 = 20\nsegment_size_log2 = 21\n",
        [](AllocatorOptions& options) {
            options.allocator = {HeapSharing::Private, 1 << 20, 21, 21, 30, 30};
            options.rca = {30, 21, 26, 4, 12, true, 30};
            options.pool = {20, 21};
            options.segment_arena = {20, 21};
        }
    );
    expect_valid(
        "[allocator]\nheap_sharing = private\nmax_threads = 1\nsize_cutoff_log2 = 5\nmax_alignment_log2 = 5\n"
        "cache_size_log2 = 0\nmax_cached_chunk_size_log2 = 0\n"
        "[rca]\nregion_size_log2 = " + to_text(conf_max_region_size_log2) + "\nmin_chunk_size_log2 = "
            + to_text(conf_min_chunk_size_log2) + "\nmax_chunk_size_log2 = 21\nsplits_log2 = 0\nretain = off\n"
        "region_cache_size_log2 = 0\n"
        "[pool]\nmax_size_log2 = 5\nsegment_size_log2 = 9\n"
        "[segment_arena]\nmax_size_log2 = 5\nsegment_size_log2 = 9\n",
        [](AllocatorOptions& options) {
            options.allocator = {HeapSharing::Private, 1, 5, 5, 0, 0};
            options.rca = {conf_max_region_size_log2, conf_min_chunk_size_log2, 21, 0, 12, false, 0};
            options.pool = {5, 9}; // a segment has to be bigger than its handle
            options.segment_arena = {5, 9};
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
    EXPECT_EQ(options.rca.min_chunk_size_log2, AllocatorOptions{}.rca.min_chunk_size_log2);

    // the second rca matters only if it is enabled
    std::string rca_huge = "[rca_huge]\npage_size_log2 = 12\nmin_chunk_size_log2 = 16\nmax_chunk_size_log2 = 21\n";
    EXPECT_EQ(parse(allocator + rca_huge + "enabled = off\n").options.allocator.max_alignment_log2, 20u);
    Loaded enabled = parse(allocator + rca_huge + "enabled = on\n");
    EXPECT_EQ(enabled.options.allocator.max_alignment_log2, AllocatorOptions{}.allocator.max_alignment_log2);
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
    EXPECT_EQ(dump(options), standard_defaults);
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
