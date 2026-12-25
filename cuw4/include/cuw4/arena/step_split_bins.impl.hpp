#pragma once

#include "cuw4/arena/step_split_bins.hpp"
#include "cuw4/base/assert.hpp"
#include "cuw4/base/conf.hpp"

namespace cuw4 {
    inline StepSplitBinsView StepSplitBinsView::create(Memory memory, const StepSplitBinsConfig& config) {
        if (CUW4_FAILS(memory.fits<StepSplitBins>(), "invalid memory") ||
            CUW4_FAILS(config.max_arena_size_log2 >= StepSplit::min_max_size_log2, "maximum arena size is too small") ||
            CUW4_FAILS(config.max_arena_size_log2 <= conf_max_chunk_size_log2, "maximum arena size is too big") ||
            CUW4_FAILS(config.num_groups && config.num_groups <= conf_max_arena_groups, "invalid number of groups")
        ) {
            return {};
        }
        auto* bins = (StepSplitBins*)memory.ptr;
        bins->current = nullptr;
        bins->num_arenas = 0;
        bins->step_split = StepSplit::create(config.max_arena_size_log2);
        bins->num_groups = config.num_groups;
        for (uint64 group = 0; group < config.num_groups; group++) {
            bins->present[group] = {};
            for (ListEntry& bin : bins->bins[group]) {
                list_init(&bin);
            }
        }
        return {bins};
    }

    inline FastArena* StepSplitBinsView::acquire(uint64 size, uint64 alignment) {
        FastArena* current = bins->current;
        if (current && FastArenaView{current}.can_allocate(size, alignment)) {
            extract(current);
            return current;
        }

        uint64 worst_size = alignment > conf_min_alignment ? size + alignment - conf_min_alignment : size;
        CUW4_ASSERT(worst_size >= size, "size is too big");
        uint64 first_bin = bins->step_split.search_bin(worst_size);
        if (first_bin == StepSplit::num_bins) {
            return nullptr;
        }
        for (uint64 group = 0; group < bins->num_groups; group++) {
            uint64 bin = bins->present[group].get_first_set(first_bin);
            if (bin != StepSplit::num_bins) {
                FastArena* arena = entry_to_arena(list_head(&bins->bins[group][bin]));
                erase_(arena, group, bin);
                return arena;
            }
        }
        return nullptr;
    }

    inline void StepSplitBinsView::release(FastArena* arena) {
        CUW4_ASSERT(arena->group < bins->num_groups, "invalid group of an arena");
        if (FastArena* spare = offer_current(bins->current, arena)) {
            uint64 bin = bins->step_split.bin(FastArenaView{spare}.remaining());
            list_push_head(&bins->bins[spare->group][bin], &spare->list_entry);
            bins->present[spare->group].set(bin);
        }
        bins->num_arenas++;
    }

    inline void StepSplitBinsView::extract(FastArena* arena) {
        CUW4_ASSERT(bins->num_arenas, "the store is empty");
        if (arena == bins->current) {
            bins->current = nullptr;
            bins->num_arenas--;
        } else {
            erase_(arena, arena->group, bins->step_split.bin(FastArenaView{arena}.remaining()));
        }
    }

    inline void StepSplitBinsView::erase_(FastArena* arena, uint64 group, uint64 bin) {
        list_erase(&arena->list_entry);
        if (list_empty(&bins->bins[group][bin])) {
            bins->present[group].unset(bin);
        }
        bins->num_arenas--;
    }
}
