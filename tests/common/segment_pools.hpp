#pragma once

#include <cstdlib>
#include <vector>

#include "cuw4/base/backoff.hpp"
#include "cuw4/base/bits.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/core/segment_retire.hpp"

namespace cuw4 {
    struct SegmentPoolChunkConfig {
        uint64 chunk_size_log2{};
        uint64 segment_size_log2{};
        uint64 reserved_size{};
        bool with_shadow{};
    };

    // Owner of segment pools with the list of retired ones.
    struct alignas(conf_owner_alignment) SegmentPoolRoot {
        // what a thread that does not own the pool does to free memory
        static void retire(SegmentPoolView pool, void* ptr, uint64 size, PoolSize pool_size) {
            auto* root = pool.header().owner<SegmentPoolRoot>();
            if (!retire_chunk(pool, ptr, size, pool_size).retired()) {
                (void)RetireReclaimView{&root->retired}.retire_ptr(pool.pool, SimpleBackoff{}, ChunkRetireOps{});
            }
        }

        RetiredChunks reclaim() {
            return {RetireReclaimView{&retired}.reclaim().ptr<ChunkHandle>()};
        }

        RetireReclaimPtr retired = RetireReclaimPtr::from_ptr(nullptr, true);
    };

    // Segment pool with its own memory aligned to its size.
    struct SegmentPoolChunk {
        SegmentPoolChunk(SegmentPoolRoot* root, const SegmentPoolChunkConfig& config)
            : root{root}, config{config}, shadow(config.with_shadow ? size() / conf_min_alignment : 0) {
            memory = (char*)std::aligned_alloc(size(), size());
            create_pool();
        }

        SegmentPoolChunk(const SegmentPoolChunk&) = delete;

        ~SegmentPoolChunk() {
            unpoison_memory(memory, size());
            std::free(memory);
        }

        // also starts a new life of the pool, as if the chunk was released and allocated again
        void create_pool() {
            (void)SegmentPoolView::create(Memory::from(&pool), {
                .owner = root,
                .type = 7,
                .memory = memory,
                .memory_size = size(),
                .segment_size_log2 = config.segment_size_log2,
                .reserved_size = config.reserved_size,
                .shadow = shadow.empty() ? Memory{} : Memory::from(shadow.data(), alloc_shadow_size(size())),
            });
        }

        uint64 size() const {
            return intpow2(config.chunk_size_log2);
        }

        bool contains(const void* ptr) const {
            return (uint64)subptr(ptr, memory) < size();
        }

        SegmentPoolView view() {
            return {&pool};
        }

        // the first member: a pointer to the pool is a pointer to the chunk
        SegmentPool pool;
        SegmentPoolRoot* root;
        SegmentPoolChunkConfig config;
        std::vector<AllocRecord> shadow;
        char* memory{};
    };

    // The simplest allocator that uses a fixed number of segment pools. A segment is in the list of its size while something in it is free.
    // An empty segment is released at once.
    struct SegmentPoolUser {
        SegmentPoolUser(const PoolConfig& sizes, uint32 num_chunks, const SegmentPoolChunkConfig& config) : sizes{sizes} {
            for (uint32 i = 0; i < num_chunks; i++) {
                chunks.push_back(new SegmentPoolChunk{&root, config});
            }
            for (ListEntry& list : segments) {
                list_init(&list);
            }
        }

        SegmentPoolUser(const SegmentPoolUser&) = delete;

        ~SegmentPoolUser() {
            for (SegmentPoolChunk* chunk : chunks) {
                delete chunk;
            }
        }

        // nullptr if there is no space for this size
        void* allocate(uint64 size, uint64 alignment) {
            const PoolSize pool_size = sizes.find(size, alignment);
            ListEntry* list = &segments[pool_size.index];
            auto* segment = cuw4_field_to_obj(list_head(list), SegmentChunkPool, list_entry);
            for (uint32 i = 0; i < chunks.size() && !segment; i++) {
                segment = chunks[i]->view().acquire(pool_size);
                if (segment) {
                    list_push_head(list, &segment->list_entry);
                    num_acquired++;
                }
            }
            if (!segment) {
                return nullptr;
            }
            SegmentChunkPoolView view{segment};
            void* ptr = view.allocate(size);
            CUW4_CHECK(ptr, "a segment that is not full has lost its chunks");
            if (view.full()) {
                list_erase(&segment->list_entry);
            }
            return ptr;
        }

        void deallocate(void* ptr, uint64 size, uint64 alignment) {
            SegmentPoolChunk* chunk = find(ptr);
            SegmentChunkPoolView segment{chunk->view().segment(ptr)};
            const bool was_full = segment.full();
            segment.deallocate(ptr, size, sizes.find(size, alignment));
            place(chunk, segment, was_full);
        }

        // any other thread
        void retire(void* ptr, uint64 size, uint64 alignment) {
            SegmentPoolRoot::retire(find(ptr)->view(), ptr, size, sizes.find(size, alignment));
        }

        // returns the number of reclaimed chunks
        uint64 reclaim() {
            uint64 num_reclaimed = 0;
            RetiredChunks pools = root.reclaim();
            while (ChunkHandle* handle = pools.pop()) {
                auto* chunk = (SegmentPoolChunk*)handle;
                RetiredSlots retired = reclaim_slots(chunk->view());
                while (RetireSlot* slot = retired.pop()) {
                    SegmentChunkPool* segment = chunk->view().segment_of(slot);
                    const bool was_full = SegmentChunkPoolView{segment}.full();
                    num_reclaimed += reclaim_chunks({segment}, slot);
                    place(chunk, {segment}, was_full);
                }
            }
            return num_reclaimed;
        }

        // after chunks were given back
        void place(SegmentPoolChunk* chunk, SegmentChunkPoolView segment, bool was_full) {
            ListEntry* entry = &segment.segment->list_entry;
            if (was_full) {
                list_push_head(&segments[segment.size().index], entry);
            }
            if (!segment.empty()) {
                return;
            }
            list_erase(entry);
            chunk->view().release(segment.segment);
            if (chunk->view().empty() && ++num_emptied % 2) {
                chunk->create_pool();
            }
        }

        SegmentPoolChunk* find(const void* ptr) const {
            for (SegmentPoolChunk* chunk : chunks) {
                if (chunk->contains(ptr)) {
                    return chunk;
                }
            }
            CUW4_ABORT("pointer does not belong to any chunk");
        }

        bool empty() const {
            for (SegmentPoolChunk* chunk : chunks) {
                if (!chunk->view().empty()) {
                    return false;
                }
            }
            return true;
        }

        PoolConfig sizes;
        SegmentPoolRoot root;
        std::vector<SegmentPoolChunk*> chunks;
        ListEntry segments[PoolSize::num_sizes];
        uint64 num_acquired{};
        uint64 num_emptied{};
    };
}
