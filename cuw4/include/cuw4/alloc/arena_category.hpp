#pragma once

// A category is a separate set of arenas and pools, so allocations of different categories never share a chunk.
// Huge takes chunks from the second rca, others take them from the main one. The name tells nothing about the size of allocations, and
// whether the pages are huge depends on the config of the rca.

#include "cuw4/base/typedefs.hpp"
#include "cuw4/core/chunk_header.hpp"

namespace cuw4 {
    enum class ArenaCategory : uint32 { General, ShortTerm, LongTerm, Huge };

    inline constexpr uint32 num_arena_categories = 4;

    enum class RcaKind : uint32 { Main, Huge };

    inline constexpr uint32 num_rcas = 2;

    constexpr RcaKind rca_kind(ArenaCategory category) {
        return category == ArenaCategory::Huge ? RcaKind::Huge : RcaKind::Main;
    }

    // Does the category use pools for the sizes they have. A short-lived allocation does not keep an arena for long, and huge pages are not
    // for small allocations.
    constexpr bool uses_pools(ArenaCategory category) {
        return category == ArenaCategory::General || category == ArenaCategory::LongTerm;
    }

    // Does the category use arenas in segments for small allocations. No category uses both them and pools.
    constexpr bool uses_segment_arenas(ArenaCategory category) {
        return category == ArenaCategory::ShortTerm;
    }

    // Which allocator of the category. The handle of a chunk is SegmentPool for Pool, ArenaSegments for Segment and FastArena for others.
    enum class ArenaKind : uint32 { Small, Large, Pool, Segment };

    inline constexpr uint32 num_arena_kinds = 4;

    // Type of a chunk stored in its header, tells what its handle is and which allocator it belongs to.
    struct ArenaType {
        // the number of categories is a power of two, so there is nothing to divide
        static constexpr ArenaType from_raw(uint32 raw) {
            return {(ArenaCategory)(raw % num_arena_categories), (ArenaKind)(raw / num_arena_categories)};
        }

        constexpr uint32 raw() const {
            return (uint32)kind * num_arena_categories + (uint32)category;
        }

        ArenaCategory category{};
        ArenaKind kind{};
    };

    static_assert(num_arena_categories * num_arena_kinds <= ChunkHeader::num_types);
}
