#pragma once

// A category is a separate set of arenas, so allocations of different categories never share a chunk.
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

    // which arena allocator of the category
    enum class ArenaKind : uint32 { Small, Large };

    inline constexpr uint32 num_arena_kinds = 2;

    // Type of an arena stored in its header, tells which arena allocator the arena belongs to.
    struct ArenaType {
        static constexpr ArenaType from_raw(uint32 raw) {
            return {(ArenaCategory)(raw / num_arena_kinds), (ArenaKind)(raw % num_arena_kinds)};
        }

        constexpr uint32 raw() const {
            return (uint32)category * num_arena_kinds + (uint32)kind;
        }

        ArenaCategory category{};
        ArenaKind kind{};
    };

    static_assert(num_arena_categories * num_arena_kinds <= ChunkHeader::num_types);
}
