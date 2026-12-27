#pragma once

#include <cstdlib>
#include <vector>

#include "common/arenas.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/arena_segments.hpp"

namespace cuw4 {
    // Chunk with arenas in segments, with its own memory aligned to its size, as chunks of the rca are. Arenas are retired to ArenaRoot.
    struct SegmentArenaChunk {
        static constexpr uint32 type = 3;

        SegmentArenaChunk(ArenaRoot* root, uint64 chunk_size_log2, uint64 segment_size_log2, bool with_shadow = false)
            : root{root}, size{intpow2(chunk_size_log2)}, segment_size_log2{segment_size_log2},
              shadow(with_shadow ? size / conf_min_alignment : 0) {
            memory = std::aligned_alloc(size, size);
            create_segments();
        }

        SegmentArenaChunk(const SegmentArenaChunk&) = delete;

        ~SegmentArenaChunk() {
            unpoison_memory(memory, size);
            std::free(memory);
        }

        // also starts a new life of the chunk
        void create_segments() {
            (void)ArenaSegmentsView::create(Memory::from(&segments), {
                .owner = root,
                .type = type,
                .memory = memory,
                .memory_size = size,
                .segment_size_log2 = segment_size_log2,
                .shadow = shadow.empty() ? Memory{} : Memory::from(shadow.data(), alloc_shadow_size(size)),
            });
        }

        ArenaSegmentsView view() {
            return {&segments};
        }

        bool contains(const void* ptr) const {
            return (uint64)subptr(ptr, memory) < size;
        }

        // the first member: a pointer to the handle is a pointer to the chunk
        ArenaSegments segments;
        ArenaRoot* root;
        uint64 size;
        uint64 segment_size_log2;
        std::vector<AllocRecord> shadow;
        void* memory{};
    };
}
