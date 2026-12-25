#pragma once

// Arena store for allocations of any size. See arena_store.hpp for the contract.
//
// Arenas are kept in bins by their remaining size, see step_split.hpp. A bitmap of non-empty bins gives the smallest arena that
// is certainly big enough, the bin is found without looking at arenas.
//
// * The search assumes the worst padding, so any arena of the found bin satisfies the request.
// * Arenas of the bin that the request itself belongs to are skipped, even if some of them are big enough. So nullptr
//   means that there is no arena with 9/8 of the worst case size plus one split of the zero step.
// * Every group has its own bins. The best fit is searched only within a group.
// * Bin zero is never searched, it collects exhausted arenas.

#include "cuw4/arena/arena_store.hpp"
#include "cuw4/arena/step_split.hpp"
#include "cuw4/base/bitmap.hpp"
#include "cuw4/base/conf.hpp"
#include "cuw4/base/list.hpp"
#include "cuw4/base/memory.hpp"
#include "cuw4/core/fast_arena.hpp"

namespace cuw4 {
    struct StepSplitBins {
        FastArena* current{};
        uint64 num_arenas{};
        StepSplit step_split{};
        uint64 num_groups{};
        // Per group, groups that are not used are never touched: the lists take 2 KiB per group.
        Bitmap<StepSplit::num_bins> present[conf_max_arena_groups]{}; // bins that are not empty
        ListEntry bins[conf_max_arena_groups][StepSplit::num_bins]{};
    };

    struct StepSplitBinsConfig {
        uint64 max_arena_size_log2{}; // from 21 to conf_max_chunk_size_log2, no arena is bigger
        uint64 num_groups{1};         // up to conf_max_arena_groups
    };

    struct StepSplitBinsView {
        // Falsy view if the config is invalid.
        static StepSplitBinsView create(Memory memory, const StepSplitBinsConfig& config);

        [[nodiscard]] FastArena* acquire(uint64 size, uint64 alignment);
        void release(FastArena* arena);
        void extract(FastArena* arena);

        FastArena* current() const {
            return bins->current;
        }

        uint64 num_arenas() const {
            return bins->num_arenas;
        }

        explicit operator bool() const {
            return bins;
        }

        void erase_(FastArena* arena, uint64 group, uint64 bin);

        StepSplitBins* bins{};
    };

    static_assert(ArenaStoreView<StepSplitBinsView>);
}

#include "cuw4/arena/step_split_bins.impl.hpp"
