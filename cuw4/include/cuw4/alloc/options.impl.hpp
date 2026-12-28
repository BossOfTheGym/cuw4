#pragma once

#include <cerrno>
#include <charconv>
#include <cstdlib>

#include "cuw4/alloc/config_parser.hpp"
#include "cuw4/alloc/options.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/raw_message.hpp"
#include "cuw4/core/segment_layout.hpp"
#include "cuw4/sys/file.hpp"

namespace cuw4 {
    template<class Options, class Visitor>
    void visit_options(Options& options, Visitor&& visit) {
        visit("allocator", "heap_sharing", options.allocator.heap_sharing);
        visit("allocator", "max_threads", options.allocator.max_threads);
        visit("allocator", "size_cutoff_log2", options.allocator.size_cutoff_log2);
        visit("allocator", "max_alignment_log2", options.allocator.max_alignment_log2);
        visit("allocator", "cache_size_log2", options.allocator.cache_size_log2);
        visit("allocator", "max_cached_chunk_size_log2", options.allocator.max_cached_chunk_size_log2);

        visit("reclaim", "retired_period", options.reclaim.retired_period);
        visit("reclaim", "dead_period", options.reclaim.dead_period);
        visit("reclaim", "max_arenas_per_reclaim", options.reclaim.max_arenas_per_reclaim);

        visit("rca", "region_size_log2", options.rca.region_size_log2);
        visit("rca", "min_chunk_size_log2", options.rca.min_chunk_size_log2);
        visit("rca", "max_chunk_size_log2", options.rca.max_chunk_size_log2);
        visit("rca", "splits_log2", options.rca.splits_log2);
        visit("rca", "retain", options.rca.retain);
        visit("rca", "region_cache_size_log2", options.rca.region_cache_size_log2);

        visit("rca_huge", "enabled", options.rca_huge.enabled);
        visit("rca_huge", "page_size_log2", options.rca_huge.config.page_size_log2);
        visit("rca_huge", "region_size_log2", options.rca_huge.config.region_size_log2);
        visit("rca_huge", "min_chunk_size_log2", options.rca_huge.config.min_chunk_size_log2);
        visit("rca_huge", "max_chunk_size_log2", options.rca_huge.config.max_chunk_size_log2);
        visit("rca_huge", "splits_log2", options.rca_huge.config.splits_log2);
        visit("rca_huge", "retain", options.rca_huge.config.retain);

        visit("pool", "max_size_log2", options.pool.max_size_log2);
        visit("pool", "segment_size_log2", options.pool.segment_size_log2);

        visit("segment_arena", "max_size_log2", options.segment_arena.max_size_log2);
        visit("segment_arena", "segment_size_log2", options.segment_arena.segment_size_log2);

        visit("diagnostics", "alloc_shadow", options.diagnostics.alloc_shadow);
        visit("diagnostics", "chunk_shadow", options.diagnostics.chunk_shadow);
    }

    // parse_value_ returns false and keeps the value if the text is wrong

    inline bool parse_value_(std::string_view text, uint64& value) {
        uint64 parsed = 0;
        const char* end = text.data() + text.size();
        auto [ptr, error] = std::from_chars(text.data(), end, parsed);
        if (error != std::errc{} || ptr != end) {
            return false;
        }
        value = parsed;
        return true;
    }

    inline bool parse_value_(std::string_view text, bool& value) {
        if (text != "on" && text != "off") {
            return false;
        }
        value = text == "on";
        return true;
    }

    inline bool parse_value_(std::string_view text, HeapSharing& value) {
        if (text != "private" && text != "shared") {
            return false;
        }
        value = text == "shared" ? HeapSharing::Shared : HeapSharing::Private;
        return true;
    }

    // returns the reason of a failure or nullptr
    inline const char* set_option_(AllocatorOptions& options, const ConfigEntry& entry) {
        const char* error = "unknown key";
        visit_options(options, [&](std::string_view section, std::string_view key, auto& field) {
            if (section == entry.section && key == entry.key) {
                error = parse_value_(entry.value, field) ? nullptr : "bad value";
            }
        });
        return error;
    }

    // Functions below return the reason why a section is invalid, nullptr if it is valid.

    constexpr const char* rca_options_error_(const RcaConfig& config) {
        if (config.min_chunk_size_log2 < conf_min_chunk_size_log2) {
            return "min_chunk_size_log2 is less than " CUW4_TEXT(CUW4_MIN_CHUNK_SIZE_LOG2);
        }
        if (config.max_chunk_size_log2 < 21) {
            return "max_chunk_size_log2 is less than 21, step-split bins need it";
        }
        return rca_config_error(config);
    }

    constexpr const char* common_options_error_(const CommonOptions& common, uint64 min_chunk_size_log2) {
        if (common.max_threads < 1 || common.max_threads > 1 << 20) {
            return "max_threads is not in [1, 1048576]";
        }
        if (common.size_cutoff_log2 < 5 || common.size_cutoff_log2 > min_chunk_size_log2) {
            return "size_cutoff_log2 is not in [5, min_chunk_size_log2]";
        }
        if (common.max_alignment_log2 < 5 || common.max_alignment_log2 > min_chunk_size_log2) {
            return "max_alignment_log2 is not in [5, min_chunk_size_log2]";
        }
        if (common.cache_size_log2 > conf_max_chunk_size_log2) {
            return "cache_size_log2 is greater than 30";
        }
        if (common.max_cached_chunk_size_log2 > conf_max_chunk_size_log2) {
            return "max_cached_chunk_size_log2 is greater than 30";
        }
        return nullptr;
    }

    constexpr const char* reclaim_options_error_(const ReclaimOptions& reclaim) {
        if (!reclaim.retired_period || !reclaim.dead_period || !reclaim.max_arenas_per_reclaim) {
            return "values must be positive";
        }
        return nullptr;
    }

    // for a section that divides chunks into segments, the other sections are valid
    constexpr const char* segment_size_error_(uint64 segment_size_log2, const CommonOptions& common, const RcaConfig& rca) {
        if (segment_size_log2 < common.max_alignment_log2) {
            return "segment_size_log2 is less than max_alignment_log2 of [allocator]";
        }
        if (segment_size_log2 > rca.min_chunk_size_log2) {
            return "segment_size_log2 is greater than min_chunk_size_log2 of [rca]";
        }
        return nullptr;
    }

    // The other sections are valid.
    constexpr const char* pool_options_error_(const PoolConfig& pool, const CommonOptions& common, const RcaConfig& rca) {
        if (!pool.enabled()) {
            return nullptr;
        }
        if (const char* error = pool_config_error(pool)) {
            return error;
        }
        if (const char* error = segment_size_error_(pool.segment_size_log2, common, rca)) {
            return error;
        }
        for (uint32 group = 0; group < PoolGroup::num_groups; group++) {
            const SegmentLayout layout{
                .chunk_size = (uint32)intpow2(rca.min_chunk_size_log2),
                .segment_size_log2 = (uint32)pool.segment_size_log2_of(group, rca.min_chunk_size_log2),
            };
            if (!layout.valid() || !layout.fits_all(pool, group)) {
                return "the smallest chunk of [rca] has no room for the greatest size of [pool] behind the handles of segments";
            }
        }
        return nullptr;
    }

    // The other sections are valid.
    constexpr const char* segment_arena_options_error_(
        const SegmentArenaConfig& arena, const CommonOptions& common, const RcaConfig& rca
    ) {
        if (!arena.enabled()) {
            return nullptr;
        }
        if (const char* error = segment_arena_config_error(arena)) {
            return error;
        }
        return segment_size_error_(arena.segment_size_log2, common, rca);
    }

    // the least size in the limits above
    static_assert(conf_min_alloc_size == 1 << 5 && conf_min_alignment == 1 << 5);

    // A section that falls back to its defaults must become valid.
    static_assert(!reclaim_options_error_(ReclaimOptions{}), "invalid build-time defaults of [reclaim], CUW4_RECLAIM_*");
    static_assert(!rca_options_error_(AllocatorOptions{}.rca), "invalid build-time defaults of [rca], CUW4_RCA_*");
    static_assert(!rca_options_error_(HugeRcaOptions{}.config), "invalid build-time defaults of [rca_huge], CUW4_RCA_HUGE_*");
    // The defaults of [allocator] must fit any valid rca.
    static_assert(
        !common_options_error_(CommonOptions{}, conf_min_chunk_size_log2),
        "invalid build-time defaults of [allocator], CUW4_ALLOCATOR_*, size_cutoff_log2 and max_alignment_log2 must not exceed "
        "CUW4_MIN_CHUNK_SIZE_LOG2"
    );
    // The defaults of [pool] and [segment_arena] do not have to fit any valid rca, only the default one.
    static_assert(
        !pool_options_error_(AllocatorOptions{}.pool, CommonOptions{}, AllocatorOptions{}.rca),
        "invalid build-time defaults of [pool], CUW4_POOL_*, they must fit the defaults of [rca] and [allocator]"
    );
    static_assert(
        !segment_arena_options_error_(AllocatorOptions{}.segment_arena, CommonOptions{}, AllocatorOptions{}.rca),
        "invalid build-time defaults of [segment_arena], CUW4_SEGMENT_ARENA_*, they must fit the defaults of [rca] and [allocator]"
    );

    template<class Section>
    void validate_section_(const char* name, const char* error, Section& section, const Section& defaults) {
        if (error) {
            RawMessage message;
            message.append("options: section [").append(name).append("] is replaced by its defaults: ").append(error);
            warn(message.text());
            section = defaults;
        }
    }

    // Turns the feature of the section off if its defaults are not valid either.
    template<class Section>
    void validate_optional_section_(
        const char* name, const char* feature, const char* error, const char* defaults_error, Section& section, const Section& defaults
    ) {
        if (error && defaults_error) {
            RawMessage message;
            message.append("options: ").append(feature).append(" are turned off: ").append(error);
            warn(message.text());
            section = {};
        } else {
            validate_section_(name, error, section, defaults);
        }
    }

    inline void validate_options(AllocatorOptions& options) {
        const AllocatorOptions defaults;
        auto& [allocator, reclaim, rca, rca_huge, pool, segment_arena, diagnostics] = options; // [diagnostics] has only switches
        validate_section_("reclaim", reclaim_options_error_(reclaim), reclaim, defaults.reclaim);
        validate_section_("rca", rca_options_error_(rca), rca, defaults.rca);
        validate_section_("rca_huge", rca_options_error_(rca_huge.config), rca_huge, defaults.rca_huge);

        // goes last because it depends on the final chunk sizes
        uint64 min_chunk_size_log2 = rca.min_chunk_size_log2;
        if (rca_huge.enabled && rca_huge.config.min_chunk_size_log2 < min_chunk_size_log2) {
            min_chunk_size_log2 = rca_huge.config.min_chunk_size_log2;
        }
        validate_section_("allocator", common_options_error_(allocator, min_chunk_size_log2), allocator, defaults.allocator);

        validate_optional_section_(
            "pool", "pools", pool_options_error_(pool, allocator, rca), pool_options_error_(defaults.pool, allocator, rca),
            pool, defaults.pool
        );
        validate_optional_section_(
            "segment_arena", "arenas in segments", segment_arena_options_error_(segment_arena, allocator, rca),
            segment_arena_options_error_(defaults.segment_arena, allocator, rca), segment_arena, defaults.segment_arena
        );
    }

    inline AllocatorOptions parse_options(std::string_view text, const char* source) {
        AllocatorOptions options;
        parse_config(text, [&](const ConfigEntry& entry) {
            const char* error = entry.error ? entry.error : set_option_(options, entry);
            if (!error) {
                return;
            }
            RawMessage message;
            message.append(source).append(":").append(entry.line).append(": ").append(error);
            if (!entry.error) {
                message.append(": [").append(entry.section).append("] ").append(entry.key).append(" = ").append(entry.value);
            }
            warn(message.text());
        });
        validate_options(options);
        return options;
    }

    inline AllocatorOptions load_options(const char* path) {
        if (!path) {
            return {};
        }
        FileContent content = read_file(path);
        if (!content) {
            uint64 error = errno;
            RawMessage message;
            message.append("options: defaults are used, cannot read ").append(path).append(", errno ").append(error);
            warn(message.text());
            return {};
        }
        AllocatorOptions options = parse_options(content.text(), path);
        content.release();
        return options;
    }

    inline AllocatorOptions load_options_from_environment() {
        return load_options(::secure_getenv(conf_config_variable));
    }
}
