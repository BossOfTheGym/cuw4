#pragma once

#include <vector>

#include <gtest/gtest.h>

#include "cuw4/alloc/tla_registry.hpp"

namespace cuw4 {
    // Main rca: 1024 chunks of 16 KiB ... 8 chunks of 2 MiB. Huge rca: 4 chunks of 2 MiB.
    inline AllocatorOptions small_options(HeapSharing sharing = HeapSharing::Private) {
        AllocatorOptions options;
        options.allocator = {
            .heap_sharing = sharing,
            .max_threads = 64,
            .size_cutoff_log2 = 12,
            .max_alignment_log2 = 12,
            .cache_size_log2 = 21,
            .max_cached_chunk_size_log2 = 30,
        };
        options.reclaim = {.retired_period = 8, .dead_period = 16, .max_arenas_per_reclaim = 4};
        options.rca = {
            .region_size_log2 = 24,
            .min_chunk_size_log2 = 14,
            .max_chunk_size_log2 = 21,
            .splits_log2 = 2,
            .page_size_log2 = 12,
            .retain = false,
        };
        options.rca_huge = {
            .enabled = true,
            .config = {
                .region_size_log2 = 23,
                .min_chunk_size_log2 = 21,
                .max_chunk_size_log2 = 21,
                .splits_log2 = 0,
                .page_size_log2 = 21,
                .retain = true,
            },
        };
        options.pool = {.max_size_log2 = 12, .segment_size_log2 = 13};
        options.segment_arena = {.max_size_log2 = 12, .segment_size_log2 = 13};
        options.diagnostics = {.alloc_shadow = false, .chunk_shadow = false};
        return options;
    }

    inline AllocatorOptions with_diagnostics(AllocatorOptions options) {
        options.diagnostics = {.alloc_shadow = true, .chunk_shadow = true};
        return options;
    }

    inline uint64 used_chunks(const RcaStats& stats) {
        uint64 used = 0;
        for (const RcaRegionStats& region : stats.regions) {
            used += region.used;
        }
        return used;
    }

    inline uint64 used_chunks(const AllocatorStats& stats) {
        return used_chunks(stats.rca) + used_chunks(stats.rca_huge);
    }

    inline uint64 occupied_tlas(const AllocatorStats& stats) {
        return stats.tlas.alive + stats.tlas.dying + stats.tlas.dead + stats.tlas.corrupted;
    }

    // One thread with a tla does what the public functions do.
    struct TlaUser {
        void* allocate(uint64 size, uint64 alignment = 16, ArenaCategory category = ArenaCategory::General) {
            CUW4_CHECK(view.tla, "a thread without a tla cannot allocate");
            TlaOperationScope scope{view.tla};
            const AllocatorLimits& limits = view.allocator->limits;
            const uint64 full = full_size(size, alignment);
            const bool usual = limits.fits_segments(category, full) && alignment <= limits.max_alignment && is_alignment(alignment);
            void* ptr = usual ? view.allocate_from_segments(category, size, alignment, full) : nullptr;
            if (!ptr) {
                ptr = view.allocate(category, size, alignment);
            }
            TlaRegistryView{view.allocator}.maintain(view.tla);
            return ptr;
        }

        void* allocate_batch(
            uint64 count, uint64 size, uint64 alignment = 16, ArenaCategory category = ArenaCategory::General
        ) {
            CUW4_CHECK(view.tla, "a thread without a tla cannot allocate");
            TlaOperationScope scope{view.tla};
            void* ptr = view.allocate_batch(category, count, size, alignment);
            TlaRegistryView{view.allocator}.maintain(view.tla);
            return ptr;
        }

        void deallocate(void* ptr, uint64 size, uint64 alignment = 16) {
            TlaOperationScope scope{view.tla};
            ChunkHandle* handle = view.find_handle(ptr);
            if (!view.tla || !handle) {
                view.deallocate(ptr, size, alignment);
            } else if (handle->header.owner() != view.tla) {
                TlaMemoryView::deallocate_remote(view, handle, ptr, size, alignment);
            } else if (!view.deallocate_to_segments(handle, ArenaType::from_raw(handle->header.type()), ptr, size, alignment)) {
                view.deallocate_own(handle, ptr, size, alignment);
            }
            TlaRegistryView{view.allocator}.maintain(view.tla);
        }

        uint64 reclaim(uint64 max_arenas = TlaMemoryView::no_limit) {
            TlaOperationScope scope{view.tla};
            return view.reclaim(max_arenas);
        }

        void release_idle() {
            TlaOperationScope scope{view.tla};
            view.release_idle();
        }

        ThreadLocalAllocatorView tla() const {
            return {view.tla};
        }

        TlaMemoryView view;
    };

    // Allocator with its own area. Tlas are owned by the thread of the test, locks of its living tlas are released at the end.
    struct TestAllocator {
        explicit TestAllocator(const AllocatorOptions& options, Allocator* prev_abandoned = nullptr)
            : view{AllocatorView::create(options, prev_abandoned)}, registry{view.allocator} {
            EXPECT_TRUE(view);
        }

        TestAllocator(const TestAllocator&) = delete;

        ~TestAllocator() {
            for (ThreadLocalAllocator* tla : owned) {
                RobustLockView{&tla->lock}.unlock();
            }
            view.destroy();
        }

        // a tla whose owner is the current thread
        TlaUser user() {
            ThreadLocalAllocator* tla = registry.acquire();
            EXPECT_NE(tla, nullptr);
            owned.push_back(tla);
            return {{view.allocator, tla}};
        }

        // for a thread that dies without releasing anything
        TlaUser mortal_user() const {
            return {{view.allocator, TlaRegistryView{view.allocator}.acquire()}};
        }

        // Enough to visit every slot and every dead tla several times.
        void cleanup_all() {
            for (uint32 i = 0; i < 4 * (view.tlas().used_bound() + conf_graveyard_slots + 1); i++) {
                registry.cleanup();
            }
        }

        AllocatorStats stats() const {
            return view.stats();
        }

        AllocatorView view;
        TlaRegistryView registry;
        std::vector<ThreadLocalAllocator*> owned;
    };
}
