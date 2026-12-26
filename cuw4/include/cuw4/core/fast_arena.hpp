#pragma once

// Fast arena: a bump allocator over a chunk that counts freed bytes. The chunk is reused when everything in it is freed.
//
//     memory                       top           size
//     | allocated, freed, padding  | not used yet |      freed <= top <= size
//
// * top and freed are multiples of conf_min_alignment, sizes are rounded up to it.
// * Alignment is reached by moving top. Skipped bytes are freed immediately, so they need no special treatment.
// * With an allocation shadow every free is verified, see alloc_shadow.hpp.
// * The memory that is not allocated is poisoned for asan, also after the arena is gone: there is nothing to destroy.
//   Whoever uses the memory for something else than a new arena must unpoison it. Poisoning is local to a process, so asan
//   cannot be used if memory is passed between processes.
//
// Threads:
// * The owner thread is the one that currently works on behalf of the owner stored in the header (holds the lock of the tla).
//   Everything is called by the owner thread, except for retire, header, memory and memory_size.
// * retire is called by any thread that is not the owner thread. It touches only the first cacheline and the shadow.
//   The pointer must come from the owner thread with proper synchronization, as any other data.
// * See retire_reclaim.hpp for the rest. If the arena was not retired before, the caller of retire links it into
//   the list of its owner:
//       if (!arena.retire(ptr, size).retired()) {
//           (void)root.retire_ptr(arena.arena, SimpleBackoff{}, FastArenaRetireOps{});
//       }
//   Otherwise the arena must not be accessed after retire. The owner thread reclaims only arenas popped from RetiredArenas.
//
// Batch: an allocation that is divided into equal pieces. Afterwards the pieces are usual allocations, each of them is freed separately.
//
//     | piece | gap | piece | gap | piece |      gaps are freed immediately, as padding

#include <type_traits>

#include "cuw4/base/conf.hpp"
#include "cuw4/base/list.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/core/alloc_shadow.hpp"
#include "cuw4/core/chunk_header.hpp"
#include "cuw4/core/retire_reclaim.hpp"

namespace cuw4 {
    struct FastArenaRange {
        void* memory{};
        uint64 size{};
        AllocRecord* records{}; // nullptr if diagnostics are off
    };

    struct alignas(conf_cacheline) FastArena {
        // Immutable while the arena is in use, read by all threads.
        ChunkHeader header{};
        FastArenaRange shared_range{};

        // Volatile, used by the owner thread only. It has its own copy of the range, so allocations from the arena do not
        // compete for a cacheline with threads that retire memory.
        alignas(conf_cacheline) ListEntry list_entry{}; // for the store that keeps the arena
        uint64 top{};
        uint64 freed{};
        FastArenaRange range{};

        // Volatile, used by all threads. Not in the first cacheline: every retire reads the owner before, that would be one more
        // miss whenever several threads retire memory of the arena.
        alignas(conf_cacheline) RetireReclaimPtr retired{}; // atomic, amount of bytes, the arena is retired if it is not zero
        FastArena* next_retired{};   // belongs to whoever retires or reclaims the arena, protected by `retired`
    };

    static_assert(sizeof(FastArena) == conf_handle_size && std::is_trivially_copyable_v<FastArena>);
    static_assert(offsetof(FastArena, header) == 0);
    // threads that retire memory write neither to what everyone reads nor to what the owner uses
    static_assert(offsetof(FastArena, retired) == 2 * conf_cacheline);

    struct FastArenaConfig {
        void* owner{};        // aligned to conf_owner_alignment
        uint32 type{};        // less than ChunkHeader::num_types
        void* memory{};       // aligned to conf_min_alignment
        uint64 memory_size{}; // multiple of conf_min_alignment, not greater than the maximum chunk size
        Memory shadow{};      // see alloc_shadow.hpp, empty if diagnostics are off
    };

    struct BatchLayout {
        // size of the allocation to divide, there is no gap after the last piece
        uint64 total_size() const {
            return (count - 1) * stride + size;
        }

        explicit operator bool() const {
            return count;
        }

        uint64 count{};
        uint64 size{};   // of a piece, not zero
        uint64 stride{}; // distance between pieces, multiple of conf_min_alignment, not less than the size
    };

    struct FastArenaView {
        // Falsy view if the config is invalid.
        static FastArenaView create(Memory handle, const FastArenaConfig& config);

        // Size must not be zero, alignment is any power of two. nullptr if the allocation does not fit.
        [[nodiscard]] void* allocate(uint64 size, uint64 alignment);
        bool can_allocate(uint64 size, uint64 alignment) const;

        // Divides an allocation of batch.total_size() bytes. It must be done before anybody else gets the pointer.
        void divide(void* ptr, const BatchLayout& batch);

        // Size is the one that was passed to allocate. An invalid free aborts, without the shadow only some of them are detected.
        void deallocate(void* ptr, uint64 size);
        // same as deallocate for other threads, returns the previous value of the retire word
        [[nodiscard]] RetireReclaimPtr retire(void* ptr, uint64 size);

        // moves the retired amount to freed, the arena must be retired
        void reclaim();
        // forgets all allocations, the arena must be resettable
        void reset();

        // nothing is in use
        bool resettable() const {
            return arena->freed == arena->top;
        }

        // nothing has been allocated since creation or reset
        bool empty() const {
            return arena->top == 0;
        }

        uint64 remaining() const {
            return arena->range.size - arena->top;
        }

        const ChunkHeader& header() const {
            return arena->header;
        }

        void* memory() const {
            return arena->shared_range.memory;
        }

        uint64 memory_size() const {
            return arena->shared_range.size;
        }

        explicit operator bool() const {
            return arena;
        }

        static AllocShadowView shadow_(const FastArenaRange& range) {
            return {range.memory, range.records};
        }

        uint64 padding_(uint64 alignment) const;
        void add_freed_(uint64 size);
        // verifies a free, must be called before the memory is given back, returns the rounded size
        static uint64 release_(const FastArenaRange& range, uint64 used_size, void* ptr, uint64 size);

        FastArena* arena{};
    };

    // for RetireReclaimView::retire_ptr
    struct FastArenaRetireOps {
        void set_next(void* arena, void* next) const {
            ((FastArena*)arena)->next_retired = (FastArena*)next;
        }
    };

    // List taken from the root by reclaim. Private to the owner thread, may be processed in parts.
    struct RetiredArenas {
        // Returns an unlinked arena, so it is safe to reclaim it. nullptr if the list is empty.
        FastArena* pop();

        FastArena* head{};
    };
}

#include "cuw4/core/fast_arena.impl.hpp"
