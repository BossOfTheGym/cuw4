# cuw4: design of the second iteration

Build-time config, minimum of 32 bytes, new shadow, batches, order of chunks, pools. Agreed with the owner on 2026-12-26, nothing of it is built
yet. Requirements are in `TASK.md`, stages in `PLAN.md`.

**(c)** marks a decision of the coordinator that the owner has not confirmed explicitly. It may be changed if there is a reason, with a note
in the report.

Why: small objects that die in random order do not scale (`small-random`: 23 ns with one thread, 197 with 12, glibc 24 and 27) and hold up to 12 times
more memory than is in use, because an arena is reused only when it is completely empty. Pools reuse the memory of a single allocation.

## Build-time config

    cmake -DCUW4_<NAME>=<value>  ->  config.hpp (generated)  ->  conf.hpp (types, static_assert)  ->  everything else

- Today `config.hpp` has only the version, the build type and `CUW4_ENABLE_CHECKS`. Defaults are literals in `alloc/options.hpp`, constants are
  scattered.
- Every key of `cuw4.conf` gets a build-time default. `AllocatorOptions` takes its initial values from `conf.hpp`.
- Tunable constants move to `conf.hpp` too: `conf_graveyard_slots`, `ArenaListView::max_probes`, `TlaMemoryView::chunk_share_log2`,
  `conf_max_region_size_log2`, `conf_min_chunk_size_log2_`, `conf_config_variable`. Constants that follow from an algorithm or a format stay where
  they are (null links, bits of a packed pointer, numbers of steps in step-split).
- An invalid value is an error of compilation or of cmake, not a warning at runtime.
- The config file read at runtime still overrides the defaults.
- (c) `cuw4.conf` in the repository shows the standard defaults, the installed one shows the defaults of the build.
- (c) `scripts/test_matrix.sh` gets one more config with non-standard defaults, otherwise nobody notices that the chain is broken.

## Minimum of 32 bytes

`conf_min_alloc_size = conf_min_alignment = 32`. Smaller requests are rounded up, as now. The consequence for pools: there is no size 48, its natural
alignment is 16, half-steps begin with 96. Sizes from 33 to 64 bytes go to 64.

## Cache of chunks

A new key in `[allocator]`, (c) `max_cached_chunk_size_log2`: bigger chunks are returned to the rca at once. The limit of the total size,
`cache_size_log2`, stays. (c) Default: no additional limit, so the behaviour does not change. Another default needs measurements.

## Allocation shadow

One table for a chunk of the rca, used by arenas, pools and batches. Replaces `ArenaShadow`.

    record = shadow[(ptr - beginning of the chunk) / 32]        8 bytes, atomic
    size of the table = size of the chunk / 4

| field | meaning |
| --- | --- |
| size | exact size that was passed to allocate, up to 2^30 |
| state | 0 never given out, 1 freed, 2 in use |

- Allocate, the owner: write {size, in use}. (c) The previous state must not be "in use", this detects a broken free list.
- Free, any thread: exchange with {size, freed}, then check the previous value: never given out or freed -> invalid or double free, another size ->
  size mismatch. One exchange without a loop: a record belongs to one allocation only.
- In a correct program nobody competes for a record. The exchange is atomic for incorrect ones: exactly one of two simultaneous frees succeeds.
- **Order: first the shadow, then the memory is given back** (added to `freed`, pushed to a list, retired). Until then the allocation counts as used,
  so neither the chunk nor its shadow can disappear.
- **The table is never reset.** An arena is reset, a segment changes its size and a chunk changes its user only when nothing in it is in use. So
  old records are "never given out" or "freed" and none of them can be taken for a live allocation. Only the message may be inexact: "double free"
  instead of "invalid free".
- What disappears: binary search, count and capacity in front of the records, sealing of an arena, the key `shadow_alloc_size_log2`.
- The table is committed and decommitted together with the chunk, as now. The key `arena_shadow` needs a better name, (c) `alloc_shadow`.

## Batches

`void* cuw4_alloc_batch(count, size, alignment)`: `count` allocations, the distance between them is `size` rounded up to `max(alignment, 32)`.
nullptr if the whole batch does not fit into the greatest chunk (mind the overflow of `count * size`).

- Always from arenas, even if the pieces are small: a chunk of a pool cannot be divided. The free finds out what it deals with by the header
  of the chunk, so nothing changes there.
- An arena moves `top` once and writes `count` records. Statistics count `count` allocations.
- (c) Only in the category `general` until somebody needs more.
- Checked on `master` 08dc312: arenas already allow to free an allocation in parts, also by different threads. Only the old shadow is against it.

## Order of chunks

Arena stores group arenas by the size of their chunks: an index of the size in the handle of the arena, lists per index, a bitmask of the
indexes that have arenas. Key in `[allocator]`, (c) `chunk_order = none | small_first | big_first`.

- `ArenaList`: a spare list per index.
- `StepSplitBins`: (c) the size of the chunk is more important than the best fit, otherwise nothing starves. Costs up to 8 x 121 lists, about 15 KiB per
  category and thread.
- The current arena is still tried first.
- (c) Default `none`. It goes to `master` if `none` is not slower than before, otherwise it stays in a branch.
- Pools may use the same order for their segment pools later.

## Pools

### Terms

| name | what |
| --- | --- |
| chunk of the rca | what `RegionChunkAllocator` gives |
| segment | part of it of a fixed size, `segment_size_log2` (18) |
| chunk (of a pool) | one allocation |
| `PoolAllocator` | in the tla, one per category: segment pools and lists of segments by size |
| `SegmentPool` | handle of a chunk of the rca, 128 bytes, in the usual place outside of the chunk |
| `SegmentChunkPool` | handle of a segment, 128 bytes, at the beginning of the chunk of the rca |

### Sizes

    size      = (half ? 3 : 1) << a,    a = 5 ... 20
    alignment = 1 << a
    powers of two: 32, 64, 128, ...     half-steps: 96, 192, 384, ...

The bin of a request: the smallest suitable size in either set, then the smaller one of the two. Both the size and the alignment must fit. No search:
`k = ceil(log2(max(size, alignment)))` gives `1 << k`; the only half-step that can be better is `3 << (k - 2)`.
If a set has no suitable size within its limit only the other one is considered. If both have none the request goes to arenas.

On the sizes of the benchmarks (log-uniform) rounding costs about 39 % with powers of two alone and 18 % with half-steps.

(c) Section `[pool]`:

| key | default | meaning |
| --- | --- | --- |
| `max_size_log2` | 12 | the greatest power of two, 0 turns the set off |
| `max_half_size_log2` | 12 | half-steps below this power of two, so up to 3 KiB, 0 turns the set off |
| `segment_size_log2` | 18 | not less than the maximum alignment, not greater than the smallest chunk of the rca |

Pools serve `general` and `long_term`. `short_term` and (c) `huge` stay on arenas. `huge` is going to be reconsidered, see
`OPEN_QUESTIONS.md`, question 5.

### Layout

    chunk of the rca:  | handles of all segments [ranges of variant 2] | chunks of segment 0 ... | segment 1 | segment 2 | ...

- Segment = `(ptr - chunk) >> segment_size_log2`, its handle has the same number.
- Chunks are numbered from the beginning of the segment: `address = segment + number * size`. The first number that can be used is stored in the
  handle: 0, or the first one behind the handles. So the formula is the same for all segments and alignment follows by itself.
- A segment without a single usable chunk is skipped for this size. A segment that is completely taken by handles is never used, neither is its handle.

### Handles

`SegmentPool` and `FastArena` begin with the same fields: header, retire word, next retired. The list of retired chunks in the tla contains both, the
type in the header tells them apart (a new `ArenaKind` or similar).

- `SegmentPool`. Shared line: common fields, memory, size. Private line: list entry, free segments, first segment never used, number of segments in use.
- `SegmentChunkPool`. Shared line: retire word (list of chunks), next retired, `a`, the half bit, the first number. It changes only while the segment is empty.
  Private line: list entry, head of free chunks, `top`, number of allocated chunks, capacity, a copy of what the owner needs from the first line.
- Free chunks are linked through their own memory, 8 bytes at the beginning. Under asan the link must be readable while the rest is poisoned.

### Operations

Allocate: cached chunk of this size -> first segment of the list of this size -> free or cached empty segment -> new chunk of the rca.

Free by the owner: shadow, then the only cached chunk of this size if the place is empty, otherwise the list of the segment. The segment was full: it goes
back to the list. The segment became empty: it is cached if there is no cached one, otherwise it returns to its segment pool. The segment pool
became empty: its chunk goes to the usual cache of chunks.

Free by another thread: the owner is read first, then shadow, then `retire_ptr(chunk)` to the segment. Whoever raises the flag of the segment retires it
to the segment pool, whoever raises the flag of the segment pool retires it to the tla. See the contract in `core/retire_reclaim.hpp`, there is just one
more level.

Reclaim by the owner: the same way back, the next link is read before the flag is reset. Reclaimed chunks go to the lists of segments, never to the
cache.

- (c) The cache is one chunk per size and one segment per `PoolAllocator`. `release_idle` gives up both.
- A cached chunk is "freed" for the shadow, but its segment counts it as used.
- (c) Statistics of pools count the size of the bin, not of the request: a retired list knows nothing else.
- An invalid free without the shadow: at least check that the address is on a chunk boundary, not below the first number, and that the bin of the request is
  the bin of the segment.

### Variants

Both have the same common part, only `PoolAllocator` and the ranges differ.

1. **simple**: segments of a size are in one list in any order. New segments come from the first segment pool that has a free one.
2. **grouped**: a list of a size consists of ranges, a range is all segments of one segment pool in this list. A segment is always put next to the others of its
   segment pool, wherever its range is. The segment pool knows the head and the tail of each of its ranges (null if there is none).
   - `list_internal`, operations on a range: add before, add after, erase, previous, next (nullptr if the neighbour is not in the range). The
     changing ones return the new head and tail. The range needs no predicate, the head and the tail are enough.
   - (c) A new range is put at the head if its segment pool is the hot one, otherwise at the tail. Ranges do not move afterwards.

### Direct retire

An experiment on top of the variant "simple", independent of the choice between the two variants.

    now:     chunk -> segment -> segment pool -> tla
    direct:  chunk -> segment pool -> tla

- Free by another thread: the owner is read first, then shadow, then `retire_ptr(chunk)` to the segment pool. Whoever raises its flag retires it to the tla.
  These are the same two levels as those of arenas, `SegmentPool` takes the place of `FastArena`.
- Reclaim: the list has chunks of different segments and sizes. For every chunk the owner reads the link to the next one, finds the segment by the address, the
  size in its handle, and puts the chunk into the list of the segment. The size cannot change meanwhile: until then the chunk counts as used, so its
  segment is not empty.
- `SegmentChunkPool` loses the retire word and the link to the next retired one. Other threads only read its shared line, for the check of the bin.
- The list may be long: up to 65536 chunks in 2 MiB, two millions in 64 MiB, before it was at most 8192 per segment. So a reclaim is limited by the number of
  chunks, not only of segment pools. (c) The rest stays in a private field of the segment pool and its flag stays raised, the contract of
  `core/retire_reclaim.hpp` allows this. The segment pool is postponed in the tla as now.

Expected gain: one atomic operation less for the first free into a segment, less code, no writes of other threads to handles of segments.
Expected loss: all threads that free into one chunk of the rca compete for one word instead of one per segment. The bigger the chunk, the worse.

### Risks to check

- Handles have the same offset in every chunk, so with many chunks they compete for the same sets of the cache. Look at `small-random-big-heap`. If it is
  visible, shift the beginning of handles from chunk to chunk.
- Reclaim walks over freed chunks, they are not in the cache.
- Objects of 16 bytes take 32 now.
