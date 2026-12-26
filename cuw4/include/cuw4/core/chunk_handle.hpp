#pragma once

// The common beginning of all chunk handles. An owner has one list of retired chunks, whatever they are divided into: the type in the
// header tells what the handle really is.
//
//     if (!retire(...).retired()) {                             // memory of the chunk, the way depends on the kind of the handle
//         (void)root.retire_ptr(chunk, SimpleBackoff{}, ChunkRetireOps{});
//     }
//
// See retire_reclaim.hpp for the rules, chunk_header.hpp for the header.

#include <type_traits>

#include "cuw4/core/chunk_header.hpp"
#include "cuw4/core/retire_reclaim.hpp"

namespace cuw4 {
    // the first field of every handle
    struct ChunkHandle {
        ChunkHeader header{};
        RetireReclaimPtr retired{};  // atomic, what is retired depends on the kind of the handle
        ChunkHandle* next_retired{}; // belongs to whoever retires or reclaims the chunk, protected by the retired flag
    };

    static_assert(std::is_trivially_copyable_v<ChunkHandle>);

    // for RetireReclaimView::retire_ptr of the owner
    struct ChunkRetireOps {
        void set_next(void* chunk, void* next) const {
            ((ChunkHandle*)chunk)->next_retired = (ChunkHandle*)next;
        }
    };

    // List taken from the owner by reclaim. Private to the owner thread, may be processed in parts.
    struct RetiredChunks {
        // Returns an unlinked chunk, so it is safe to reclaim it. nullptr if the list is empty.
        ChunkHandle* pop() {
            ChunkHandle* chunk = head;
            if (chunk) {
                head = chunk->next_retired;
                chunk->next_retired = nullptr;
            }
            return chunk;
        }

        // Puts back a chunk that is not reclaimed completely, its flag must be still raised.
        void push(ChunkHandle* chunk) {
            chunk->next_retired = head;
            head = chunk;
        }

        ChunkHandle* head{};
    };
}
