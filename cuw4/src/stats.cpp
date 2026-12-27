// Conversion of statistics to the public structs.

#include "cuw4/alloc/process.hpp"
#include "cuw4/alloc/stats.hpp"
#include "cuw4/cuw4.hpp"

using namespace cuw4;

static_assert(CUW4_NUM_CATEGORIES == num_arena_categories);
static_assert(CUW4_CATEGORY_GENERAL == (uint32)ArenaCategory::General);
static_assert(CUW4_CATEGORY_SHORT_TERM == (uint32)ArenaCategory::ShortTerm);
static_assert(CUW4_CATEGORY_LONG_TERM == (uint32)ArenaCategory::LongTerm);
static_assert(CUW4_CATEGORY_HUGE == (uint32)ArenaCategory::Huge);
static_assert(CUW4_MAX_REGIONS == conf_max_regions);

namespace {
    cuw4_amount to_public(const AmountStats& amount) {
        return {.count = amount.count, .bytes = amount.bytes};
    }

    void to_public(const AmountStats (&amounts)[num_arena_categories], cuw4_amount (&result)[CUW4_NUM_CATEGORIES]) {
        for (uint32 i = 0; i < num_arena_categories; i++) {
            result[i] = to_public(amounts[i]);
        }
    }

    cuw4_rca_stats to_public(const RcaStats& stats) {
        cuw4_rca_stats result{.num_regions = stats.num_regions, .regions = {}};
        for (uint32 i = 0; i < stats.num_regions; i++) {
            const RcaRegionStats& region = stats.regions[i];
            result.regions[i] = {.total = region.total, .used = region.used, .committed = region.committed};
        }
        return result;
    }
}

void cuw4_thread_stats(cuw4_thread_stats_t* result) {
    *result = {};
    if (!thread_state.tla) {
        return;
    }
    const auto [operations, memory] = TlaMemoryView{current_allocator(), thread_state.tla}.stats();
    result->allocated = to_public(operations.allocated);
    result->freed = to_public(operations.freed);
    result->freed_remotely = to_public(operations.freed_remotely);
    result->reclaimed = to_public(operations.reclaimed);
    to_public(memory.chunks, result->chunks);
    for (const AmountStats& cached : memory.cached_chunks) {
        result->cached_chunks.count += cached.count;
        result->cached_chunks.bytes += cached.bytes;
    }
    result->postponed_arenas = memory.postponed_arenas;
}

void cuw4_allocator_stats(cuw4_allocator_stats_t* result) {
    *result = {};
    Allocator* allocator = current_allocator();
    if (!allocator) {
        return;
    }
    const AllocatorStats stats = AllocatorView{allocator}.stats();
    result->rca = to_public(stats.rca);
    result->rca_huge = to_public(stats.rca_huge);
    to_public(stats.chunks, result->chunks);
    result->cached_chunks = to_public(stats.cached_chunks);
    result->tlas_free = stats.tlas.free;
    result->tlas_alive = stats.tlas.alive;
    result->tlas_dying = stats.tlas.dying;
    result->tlas_dead = stats.tlas.dead;
    result->tlas_corrupted = stats.tlas.corrupted;
    result->abandoned_frees = stats.abandoned_frees;
}
