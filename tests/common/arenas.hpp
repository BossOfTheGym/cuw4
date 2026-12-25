#pragma once

#include <cstdlib>
#include <vector>

#include "cuw4/base/backoff.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/fast_arena.hpp"

namespace cuw4 {
    // Owner of arenas with the list of retired ones.
    struct alignas(conf_owner_alignment) ArenaRoot {
        // what a thread that does not own the arena does to free memory
        static void retire(FastArena* arena, void* ptr, uint64 size) {
            auto* root = FastArenaView{arena}.header().owner<ArenaRoot>();
            if (!FastArenaView{arena}.retire(ptr, size).retired()) {
                (void)RetireReclaimView{&root->retired}.retire_ptr(arena, SimpleBackoff{}, FastArenaRetireOps{});
            }
        }

        RetiredArenas reclaim() {
            return {RetireReclaimView{&retired}.reclaim().ptr<FastArena>()};
        }

        RetireReclaimPtr retired = RetireReclaimPtr::from_ptr(nullptr, true);
    };

    // Arena with its own memory aligned to a page.
    struct ArenaChunk {
        static constexpr uint64 alignment = 4096;

        ArenaChunk(ArenaRoot* root, uint64 size, bool with_shadow = false, uint32 group = 0)
            : root{root}, size{size}, group{group}, shadow(with_shadow ? size / conf_min_alignment : 0) {
            memory = std::aligned_alloc(alignment, align(size, alignment));
            create_arena();
        }

        ArenaChunk(const ArenaChunk&) = delete;

        ~ArenaChunk() {
            unpoison_memory(memory, size);
            std::free(memory);
        }

        // also starts a new life of the arena, as if the chunk was released and allocated again
        void create_arena() {
            (void)FastArenaView::create(Memory::from(&arena), {
                .owner = root,
                .type = 1,
                .group = group,
                .memory = memory,
                .memory_size = size,
                .shadow = shadow.empty() ? Memory{} : Memory::from(shadow.data(), alloc_shadow_size(size)),
            });
        }

        FastArenaView view() {
            return {&arena};
        }

        // the first member: a pointer to the arena is a pointer to the chunk
        FastArena arena;
        ArenaRoot* root;
        uint64 size;
        uint32 group;
        std::vector<AllocRecord> shadow;
        void* memory{};
    };

    inline ArenaChunk* arena_to_chunk(FastArena* arena) {
        return (ArenaChunk*)arena;
    }
}
