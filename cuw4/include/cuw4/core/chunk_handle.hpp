#pragma once

// The common beginning of all chunk handles. An owner has one list of retired chunks, whatever they are divided into: the type in the
// header tells what the handle really is.
//
//     if (!retire(...).retired()) {                             // memory of the chunk, the way depends on the kind of the handle
//         (void)root.retire_ptr(chunk, SimpleBackoff{}, ChunkRetireOps{});
//     }
//
// Every handle has three cachelines:
//     1. ChunkHandle and what else all threads read: every free reads the owner;
//     2. what only the owner uses;
//     3. the retire word and the link, written by threads that free memory of others. What the word holds depends on the kind of the handle.
// See retire_reclaim.hpp for the rules, chunk_header.hpp for the header.
//
// An arena in a segment of a chunk has such a handle too, see arena_segments.hpp. It is retired by itself, not the chunk.

#include <type_traits>

#include "cuw4/base/conf.hpp"
#include "cuw4/base/ptr.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/chunk_header.hpp"
#include "cuw4/core/retire_reclaim.hpp"

namespace cuw4 {
    // the first field of every handle
    struct ChunkHandle {
        static constexpr uint64 next_retired_offset = 2 * conf_cacheline + sizeof(RetireReclaimPtr);

        // Field of every handle. Belongs to whoever retires or reclaims the chunk, protected by the retired flag.
        ChunkHandle*& next_retired() {
            // asan: the handle of an arena in a segment is in memory that another process may have poisoned for itself
            unpoison_memory(this, conf_handle_size);
            return *(ChunkHandle**)advance_ptr(this, (ptrdiff)next_retired_offset);
        }

        ChunkHeader header{};
    };

    static_assert(std::is_trivially_copyable_v<ChunkHandle>);

    // for RetireReclaimView::retire_ptr of the owner
    struct ChunkRetireOps {
        void set_next(void* chunk, void* next) const {
            ((ChunkHandle*)chunk)->next_retired() = (ChunkHandle*)next;
        }
    };

    // List taken from the owner by reclaim. Private to the owner thread, may be processed in parts.
    struct RetiredChunks {
        // Returns an unlinked chunk, so it is safe to reclaim it. nullptr if the list is empty.
        ChunkHandle* pop() {
            ChunkHandle* chunk = head;
            if (chunk) {
                head = chunk->next_retired();
                chunk->next_retired() = nullptr;
            }
            return chunk;
        }

        ChunkHandle* head{};
    };
}
