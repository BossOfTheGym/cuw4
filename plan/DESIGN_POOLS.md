# cuw4: design of the second iteration

Pools. Agreed with the owner on 2026-12-26. What is built has moved to `DESIGN.md`: the allocation shadow, batches, pools of the variant "grouped".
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

Built, here the variant "grouped": see "segment pools", "pool allocator", "tla" and "glue" in `DESIGN.md`. Two things differ from what was designed here, both were slower
as designed, the numbers are in "pool allocator":

- the cache of chunks is used only when a segment is full or about to become empty, not for every free;
- there is one cached empty segment per size, not one per `PoolAllocator`.

`huge` stays on arenas for now, it is going to be reconsidered, see `OPEN_QUESTIONS.md`, question 5.

Two parts are left to try, each is an experiment on top of what is built.

### Variants

Both have the same common part, only `PoolAllocator` and the ranges differ. The handle of a segment has also got a pointer to its segment
pool, `SegmentPoolView` gives access to the reserved place.

1. **simple**, built in `experiment/pools-simple`: segments of a size are in one list in any order. New segments come from the first segment pool that has a free one.
2. **grouped**, built in this branch, see "pool allocator" in `DESIGN.md` for the details: a list of a size consists of ranges, a range is all segments of one segment pool in this list. A segment is always put next to the others of its
   segment pool, wherever its range is. The segment pool knows the head and the tail of each of its ranges (null if there is none).
   - `list_internal`, operations on a range: add before, add after, erase, previous, next (nullptr if the neighbour is not in the range). The
     changing ones return the new head and tail. The range needs no predicate, the head and the tail are enough.
   - (c) A new range is put at the head if its segment pool is the hot one, otherwise at the tail. Ranges do not move afterwards. Hot is a pool
     that has no free segments or is the first one in the list of pools.

### Direct retire

An experiment on top of the variant "simple", independent of the choice between the two variants. Call sites: `TlaMemoryView::deallocate_remote_` and
`PoolAllocatorView::reclaim`.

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
- Objects of 16 bytes take 32 now.
