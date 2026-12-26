# cuw4: design of the second iteration

Pools. Agreed with the owner on 2026-12-26. What is built has moved to `DESIGN.md`: the allocation shadow, batches, the common part of pools.
Requirements are in `TASK.md`, stages in `PLAN.md`.

**(c)** marks a decision of the coordinator that the owner has not confirmed explicitly. It may be changed if there is a reason, with a note
in the report.

Why: small objects that die in random order do not scale (`small-random`: 23 ns with one thread, 197 with 12, glibc 24 and 27) and hold up to 12 times
more memory than is in use, because an arena is reused only when it is completely empty. Pools reuse the memory of a single allocation.

## Order of chunks

Built and measured on 2026-12-26, **not merged**: branch `experiment/chunk-order`, results in its `docs/benchmarks.md`.

- Neither `small_first` nor `big_first` lowers the peak of memory, speed is equal. An arena does not get memory back piece by piece, so the order only
  decides who uses the rest of an arena, and this is next to nothing.
- `none` is 2 % slower than the version without the option (`small-lifo`, `small-fifo`), the tla grows from 12 to 64 KiB.
- For segment pools it may be different, their memory is reused. Try it there after the variant is chosen, `alloc/chunk_order.hpp` of the branch fits.

## Pools

Built, see "segment pools" in `DESIGN.md`: sizes, layout, `SegmentChunkPool`, `SegmentPool`, retire and reclaim, options `[pool]`, the common beginning of handles.
Not built: `PoolAllocator`, the caches, the connection to the tla.

`PoolAllocator` is in the tla, one per category: segment pools and lists of segments by size. A new `ArenaKind` or similar tells a segment pool from an arena.

Pools serve `general` and `long_term`. `short_term` and (c) `huge` stay on arenas. `huge` is going to be reconsidered, see `OPEN_QUESTIONS.md`, question 5.
A request that `PoolConfig::find` has no size for goes to arenas.

### Operations

Allocate: cached chunk of this size -> first segment of the list of this size -> free or cached empty segment -> new chunk of the rca.

Batches bypass pools, their chunks cannot be divided. `TlaMemoryView::allocate_batch` calls `allocate` now, with pools it needs only the part that
goes to arenas.

Free by the owner: shadow, then the only cached chunk of this size if the place is empty, otherwise the list of the segment. The segment was full: it goes
back to the list. The segment became empty: it is cached if there is no cached one, otherwise it returns to its segment pool. The segment pool
became empty: its chunk goes to the usual cache of chunks.

Free by another thread: the owner is read first, then `retire_chunk`, then the segment pool is retired to the tla if it was not retired yet.

Reclaim by the owner: `reclaim_segments` and `reclaim_chunks`, see `core/segment_retire.hpp`. A segment that was full goes back to its list, an empty one as after a free.
Reclaimed chunks go to the lists of segments, never to the cache.

- (c) The cache is one chunk per size and one segment per `PoolAllocator`. `release_idle` gives up both.
- A cached chunk is "freed" for the shadow, but its segment counts it as used.
- (c) Statistics of pools count the size of the bin, not of the request: a retired list knows nothing else.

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
  Only `core/segment_retire.hpp` and an assert in `SegmentPoolView::release` use these fields, giving out chunks does not depend on them.
- The list may be long: up to 65536 chunks in 2 MiB, two millions in 64 MiB, before it was at most 8192 per segment. So a reclaim is limited by the number of
  chunks, not only of segment pools. (c) The rest stays in a private field of the segment pool and its flag stays raised, the contract of
  `core/retire_reclaim.hpp` allows this. The segment pool is postponed in the tla as now.

Expected gain: one atomic operation less for the first free into a segment, less code, no writes of other threads to handles of segments.
Expected loss: all threads that free into one chunk of the rca compete for one word instead of one per segment. The bigger the chunk, the worse.

### Risks to check

- Handles have the same offset in every chunk, so with many chunks they compete for the same sets of the cache. Look at `small-random-big-heap`. If it is
  visible, shift the beginning of handles from chunk to chunk.
- Reclaim walks over freed chunks, they are not in the cache: 30 - 90 ns per chunk if they come from a core with another L3, 3 ns if they are in L2.
- `find` takes about 8 cycles, it is needed by allocate and by free. The rest of both takes 6 cycles each.
- A segment pool whose only free segment is the one behind the handles has no place for the greatest sizes, `acquire` gives nullptr. Such pools should not hide
  others. With the default config this segment fits all sizes.
- Objects of 16 bytes take 32 now.
