#pragma once

// Arena segments: a chunk of the rca that is divided into segments of equal size, every segment is a small FastArena. It only gives out the
// arenas and takes them back, see arena/segment_arena_allocator.hpp for the order in which they are used.
//
//     chunk     | segment 0             | segment 1             | ...
//     segment   | handle | memory of the arena      |
//
// * The handle of an arena is a usual FastArena at the beginning of its segment, so it is found by clearing the low bits of a pointer. The
//   header of the handle is a copy of the header of the chunk.
// * All handles have the same offset, so they compete for a few sets of the cache if there are many arenas. This is the price of the simple
//   address.
// * Arenas that were used before are given out first, the last one that was released goes first.
// * An arena is created when its segment is used for the first time, until then nothing in the segment is touched. A free into such a segment
//   is detected: what is there is not a handle, or it is the one of the previous user of the chunk, whose arena is empty.
// * The chunk can be used for something else as soon as all arenas are released, there is nothing to destroy. asan: what is not given out is
//   poisoned, also afterwards, see fast_arena.hpp. Handles are in memory that another process may have poisoned for itself, so a handle is
//   unpoisoned when it is found by a pointer or in the list of retired ones. Whoever has it in a list of its own calls unpoison_handles when
//   the list passes to another process.
//
// Retirement does not know about the chunk: an arena is a direct child of the tla, as big arenas are. Arenas with something in use
// keep the chunk, and an arena is in use until everything in it is reclaimed.
//
// Threads: everything is called by the owner thread, except for header, memory and shared_arena.

#include <type_traits>

#include "cuw4/base/bits.hpp"
#include "cuw4/base/conf.hpp"
#include "cuw4/base/list.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/core/alloc_shadow.hpp"
#include "cuw4/core/chunk_handle.hpp"
#include "cuw4/core/fast_arena.hpp"

namespace cuw4 {
    // Any request that takes at most a half of a segment together with its alignment (see full_size) fits into an empty arena: the middle of
    // the segment is aligned enough, and the handle ends before it.
    constexpr uint64 max_full_size_of_segment(uint64 segment_size_log2) {
        return intpow2(segment_size_log2) / 2;
    }

    // the handle takes at most a half of the least segment
    inline constexpr uint64 min_arena_segment_size_log2 = 9;
    static_assert(sizeof(FastArena) <= max_full_size_of_segment(min_arena_segment_size_log2));

    // Which requests go to arenas in segments. Describes all of them in an allocator.
    struct SegmentArenaConfig {
        constexpr bool enabled() const {
            return max_size_log2;
        }

        // the greatest full_size, zero if there are none
        constexpr uint64 max_size() const {
            return max_size_log2 ? intpow2(max_size_log2) : 0;
        }

        uint64 max_size_log2{}; // zero turns them off
        uint64 segment_size_log2{};
    };

    // Returns the reason why the config is invalid, nullptr if it is valid.
    constexpr const char* segment_arena_config_error(const SegmentArenaConfig& config) {
        if (config.segment_size_log2 < min_arena_segment_size_log2 || config.segment_size_log2 > conf_max_chunk_size_log2) {
            return "segment_size_log2 is not in [9, 30]";
        }
        if (config.max_size_log2 && config.max_size_log2 < 5) {
            return "max_size_log2 is neither 0 nor at least 5";
        }
        if (config.max_size_log2 >= config.segment_size_log2) {
            return "max_size_log2 is not less than segment_size_log2, an arena serves at most a half of its segment";
        }
        return nullptr;
    }

    // numbers in the messages above
    static_assert(min_arena_segment_size_log2 == 9 && conf_max_chunk_size_log2 == 30);
    static_assert(conf_min_alloc_size == 1 << 5 && conf_min_alignment == 1 << 5);

    // Handle of the chunk. The common beginning is there, but the chunk itself is never retired.
    struct alignas(conf_cacheline) ArenaSegments {
        // Immutable, read by every free of any thread.
        ChunkHandle chunk{};
        void* memory{};
        AllocRecord* records{}; // nullptr if diagnostics are off
        uint64 segment_size{};
        uint32 num_segments{};

        // Used by the owner thread only, when a whole arena is given out or released.
        alignas(conf_cacheline) ListEntry list_entry{}; // for whoever keeps the chunk
        ListEntry free{};                               // list of arenas
        uint32 top{};                                   // the first segment that was never used
        uint32 num_used{};
    };

    static_assert(sizeof(ArenaSegments) <= conf_handle_size && std::is_trivially_copyable_v<ArenaSegments>);
    static_assert(offsetof(ArenaSegments, chunk) == 0);

    struct ArenaSegmentsConfig {
        void* owner{};              // aligned to conf_owner_alignment
        uint32 type{};              // less than ChunkHeader::num_types, the same for the chunk and its arenas
        void* memory{};             // aligned to the size of a segment
        uint64 memory_size{};       // multiple of the size of a segment, not greater than the maximum chunk size
        uint64 segment_size_log2{}; // at least min_arena_segment_size_log2
        Memory shadow{};            // see alloc_shadow.hpp, empty if diagnostics are off
    };

    struct ArenaSegmentsView {
        // Falsy view if the config is invalid.
        static ArenaSegmentsView create(Memory handle, const ArenaSegmentsConfig& config);

        // an empty arena, nullptr if there is none
        [[nodiscard]] FastArena* acquire();
        // nothing in the arena may be in use, it is reset
        void release(FastArena* arena);

        // Arena that contains the pointer, the pointer must belong to the chunk. Aborts if the segment was never used.
        FastArena* arena(const void* ptr) const;
        // same for other threads
        FastArena* shared_arena(const void* ptr) const;

        // all handles, see the top of the file
        void unpoison_handles() const;

        // no arena is in use
        bool empty() const {
            return segments->num_used == 0;
        }

        // every arena is in use
        bool full() const {
            return segments->num_used == segments->num_segments;
        }

        uint32 num_used() const {
            return segments->num_used;
        }

        uint32 num_segments() const {
            return segments->num_segments;
        }

        const ChunkHeader& header() const {
            return segments->chunk.header;
        }

        void* memory() const {
            return segments->memory;
        }

        explicit operator bool() const {
            return segments;
        }

        // the address may be anywhere in the segment
        FastArena* handle_(const void* ptr) const;
        void* segment_(uint32 index) const;
        FastArena* create_arena_(uint32 index);

        ArenaSegments* segments{};
    };
}

#include "cuw4/core/arena_segments.impl.hpp"
