# Architecture

## Terms

- **Chunk**: a block of memory whose size is a power of two, 2 MiB to 64 MiB by default. A chunk is aligned to its size.
  Memory is requested from the system and returned to it only in chunks.
- **Region chunk allocator (rca)**: the source of chunks, shared by all threads. It has a **region** of address space
  for every chunk size. Chunks of region `i` have the size `min_chunk_size << i`.
- **Chunk handle**: 192 bytes of metadata that belong to a chunk but are stored outside of it. Not to be confused with
  `cuw4_handle` of the public interface, which is a pointer with a size and an alignment.
- **Arena**: a chunk that is being divided into allocations, one after another. Allocation moves a pointer called `top`.
  Free only adds the size to a counter. When everything allocated has been freed, the arena starts from the beginning.
- **Pool**: a chunk that is divided into allocations of a few fixed sizes. The memory of a single allocation is used again as soon as it is
  freed. The chunk consists of **segments**, all allocations of a segment have one size.
- **Arena in a segment**: a small arena in a segment of a chunk, 64 KiB by default. Short-lived allocations are made from them.
- **Arena store**: a set of arenas and a policy that selects one of them for a request.
- **Arena allocator**: operations of allocation and free over an arena store. **Pool allocator**: the same over pools.
- **Thread local allocator (tla)**: the arenas, the pools and the unused chunks of one thread. It lives in shared memory, not in
  thread local storage, and may outlive its thread and pass to another one. It is the **owner** of its chunks.
- **Retire**: to free memory that belongs to a tla of another thread. The amount is left at the arena, or the memory itself at the
  pool, the owner takes it back later. Taking it back is called **reclaim**.
- **Graveyard**: a place for tlas whose threads are dead but whose memory is still in use.
- **Category**: a separate set of arenas and pools in every tla. Allocations of different categories never share a chunk.

## Layers

```
    api      C interface, cuw4.hpp
     |
    alloc    options, statistics, tla, the allocator as a whole, global state, thread exit, fork
     |
    arena    arena stores, the arena allocator, the pool allocator
     |
    core     rca, arena, segments of pools, retire-reclaim, graveyard, pool of tlas, records for diagnostics
     |
    atomic   lock-free lists, counters
     |
    sys      virtual memory, huge pages, reading of files, lock that detects the death of its owner
     |
    base     types, constants, checks, bits, pointers, list, bitmap
```

Directories in [cuw4/include/cuw4](../cuw4/include/cuw4) have the same names. A layer includes only itself and the
layers below it. Only [process.hpp](../cuw4/include/cuw4/alloc/process.hpp) has global state, it is a part of the library
`cuw4::cuw4` as well as the api. Code of the lower layers that calls the system is in `.cpp` files,
[src/base](../cuw4/src/base) and [src/sys](../cuw4/src/sys), they make the static library `cuw4::core`. Everything else is
header-only.

Data and functions are separated. `struct Thing` is plain data. `struct ThingView` holds a pointer to it and has the
functions. `ThingView::create` builds the object in memory provided by the caller. `file.hpp` contains declarations and
the contract, `file.impl.hpp` or `file.cpp` contains definitions.

## Where to look

| question | header |
| --- | --- |
| how memory is divided inside of a chunk | [fast_arena.hpp](../cuw4/include/cuw4/core/fast_arena.hpp) |
| how a chunk is divided into segments of equal allocations | [segment_pool.hpp](../cuw4/include/cuw4/core/segment_pool.hpp), [segment_chunk_pool.hpp](../cuw4/include/cuw4/core/segment_chunk_pool.hpp) |
| how memory returns to its owner | [retire_reclaim.hpp](../cuw4/include/cuw4/core/retire_reclaim.hpp) |
| how chunks are given out | [region_chunk_allocator.hpp](../cuw4/include/cuw4/core/region_chunk_allocator.hpp) |
| how an arena is selected | [arena_store.hpp](../cuw4/include/cuw4/arena/arena_store.hpp), [arena_list.hpp](../cuw4/include/cuw4/arena/arena_list.hpp), [step_split_bins.hpp](../cuw4/include/cuw4/arena/step_split_bins.hpp) |
| how a chunk is divided into small arenas | [arena_segments.hpp](../cuw4/include/cuw4/core/arena_segments.hpp) |
| how a small arena is selected | [segment_arena_allocator.hpp](../cuw4/include/cuw4/arena/segment_arena_allocator.hpp) |
| how a segment of a pool is selected | [pool_allocator.hpp](../cuw4/include/cuw4/arena/pool_allocator.hpp) |
| how allocation and free are put together | [tla_view.hpp](../cuw4/include/cuw4/alloc/tla_view.hpp) |
| what happens after the death of a thread | [tla_registry.hpp](../cuw4/include/cuw4/alloc/tla_registry.hpp), [graveyard.hpp](../cuw4/include/cuw4/core/graveyard.hpp) |
| what happens on fork | [process.hpp](../cuw4/include/cuw4/alloc/process.hpp) |

## What a tla contains

```
    tla
     |-- general      small | large | pools
     |-- short term   small | large | arenas in segments
     |-- long term    small | large | pools
     |-- huge         small | large           chunks from the second rca, if it is enabled
     |-- cached chunks
     |-- list of arenas and pools retired by other threads
     `-- statistics
```

Every category has two arena allocators. `small` serves requests whose size and alignment are both at most 16 KiB
(`size_cutoff_log2`), `large` serves the rest. They differ in their stores: `small` has a plain list and tries a few
arenas, `large` sorts arenas by the space that is left.

`general` and `long term` also have pools, `short term` has arenas in segments. By default pools take the requests up to 256 KiB, arenas in
segments up to 32 KiB. The limits are `max_size_log2` in the sections `[pool]` and `[segment_arena]` of the config, 0 turns them off. Both are
above the limit of `small` arenas, so these get only batches.

Sizes of pools are powers of two from 32 and half-steps from 96 (96, 192, ... 196608). Arenas in segments take any size and alignment, there
are no classes of sizes. Allocations of `short term` do not live long enough to hold an arena, so arenas are better for them: they are faster
and do not round sizes up. An arena of 64 KiB is empty sooner than one of 2 MiB, so its memory is used again while it is still in the cache,
and an object that lives longer than expected keeps less memory.

There are two rcas. The main one serves all categories except `huge`. The second one, `rca_huge`, is off by default and
has its own chunk sizes and page size.

## Allocation

1. If the thread has no tla it gets one: a tla of a dead thread if there is any, otherwise a new one.
2. The category, the size and the alignment select an arena allocator of the tla, its pools or its arenas in segments.
3. The current arena of its store is tried first. Usually it has space, then nothing else happens.
4. Otherwise the store looks for another arena.
5. Otherwise the tla reclaims what other threads have retired and tries again.
6. Otherwise a new arena is created in a chunk, taken from the cache of the tla or from the rca. The preferred size of
   the chunk is 1/64 of the memory that the category already has in this tla, but at least the smallest one. A small
   chunk becomes empty sooner than a big one. The growth keeps the number of chunks low: a thread has at most 64 chunks
   more each time its memory doubles.
7. Before giving up, the tla releases all its unused chunks, then cleans up after dead threads, and tries once more
   after each step.

Alignment is reached by moving `top` to the next aligned address. The skipped bytes are counted as freed at once.

Steps 3 and 4 are different for requests that go to segments. For `short term` a segment is an arena:

```
    chunk   | h | arena            | h | arena            | h | arena            | ...      segments of 64 KiB, h is the handle of the arena

    current ---- the request does not fit ----> full ---- everything in it is freed ----> free ----> current
```

3. The current arena moves its `top`.
4. If the request does not fit, the arena is left and nobody looks for space in it anymore. The next one is the arena that became free last.
   If there is none, it is a segment of the chunk that was never used.

For `general` and `long term` a segment belongs to a pool: a chunk of the rca is divided into segments, and a segment serves one size
until it is empty.

```
    pool    | handles | 100 bytes | 1000 bytes   | 100 bytes    | free         | ...        segments of 256 KiB
                      | o . o o . | o o o o o .  | o o o o o o  |              |            o in use, . free
```

3. The first segment in the list of the size gives its last freed piece, or the next one that was never used. A segment that has nothing
   left leaves the list when an allocation comes across it, and comes back after the next free.
4. If the list is empty, a segment that is not in use gets the size, from any pool of the category.

## Batch

`cuw4_alloc_batch(count, size, alignment)` allocates one block for the whole batch in the way described above, then the
arena divides it:

```
    | piece | gap | piece | gap | piece |        distance = size rounded up to the greater of the alignment and 32
```

Gaps are counted as freed at once. Afterwards nothing remembers the batch: a piece is a usual allocation, it is freed and
counted in the statistics separately. Pieces that are freed do not make room for anything until the whole arena is freed,
this is the same for all allocations of arenas. A batch always comes from an arena, whatever the size of its pieces is.

A batch has to fit into one chunk. Without diagnostics its price does not depend on the count.

## Free

1. The address tells which rca the pointer belongs to, which chunk it is in, and where the chunk handle is. See [memory
   layout](memory-layout.md).
2. The chunk handle tells the owner of the chunk and the allocator of the tla that the arena or the pool belongs to.
3. If the owner is the tla of the calling thread, the size is added to the counter of the arena. If nothing in the arena is in use anymore,
   the arena is reset. The current arena of the store stays in place, any other one gives its chunk to the cache of the tla. The cache is
   limited: 64 MiB (`cache_size_log2`), or as much as the chunks in use if it is more. What exceeds the limit goes back to the rca, which
   keeps a few chunks for other threads (`region_cache_size_log2`) and returns the memory of the rest to the system. The size of a cached chunk can be limited too (`max_cached_chunk_size_log2`), by default it is not.
   Chunks of `[rca_huge]` have a separate cache with the same rule. The handle of an arena in a segment is at the beginning of the segment:
   the address with the low bits cleared. If the arena is empty and is not the current one, it becomes free. A chunk whose arenas are all
   free goes to the same cache, but one such chunk is kept, so that nothing goes back and forth at the border. In a pool the piece goes back
   to its segment. An empty segment can get any other size, a pool without used segments gives its chunk to the same cache. One empty
   segment of every size stays in its list, so that nothing goes back and forth when a thread allocates and frees by turns. Other sizes get
   it when there is no memory for a new chunk.
4. If the owner is another tla, the memory is retired.

```
    thread B frees memory of thread A

    arena       retired bytes += size
    tla of A    list of retired arenas <- arena, only if the arena is not there yet
                    ...
    thread A    takes the whole list, adds retired bytes of every arena to its counter
```

An arena in a segment is retired in the same way, by itself. Its chunk is not involved: it cannot be released while the arena is in use.

A pool has one level more: a piece is linked into the list of its segment, the segment into the list of the pool, and the pool into the list of
the tla. Every step is done only by whoever finds the previous list empty. The list of a segment knows its
last piece and their number, so the owner takes back all of them at once.

A thread reclaims every 256 of its operations (`retired_period`) and when it needs a new arena. Every 1024 operations
(`dead_period`) it does a small part of the cleaning up after dead threads.

## What this design costs

- Memory inside of an arena is not reused piece by piece. One live allocation keeps the whole chunk, so allocations with
  different lifetimes should go to different categories. This concerns everything above 256 KiB and batches.
- `short term` up to 32 KiB: one live allocation keeps its segment and not the whole chunk. But a chunk returns to the system only as a whole,
  so a few allocations that live long after all may keep many chunks. If this is what the program does, `general` is better.
- Handles of arenas in segments have equal offsets, so they compete for a few sets of the cache if there are many arenas.
- Pools reuse every piece, but round sizes up, by 18 % on average. An allocation from a pool costs more instructions than one from an arena.
  One live allocation keeps its segment for one size and keeps the chunk from the system.
- What other threads free into pools is linked through the freed memory itself, so the thread that frees writes to it, and the owner reads it from the cache of
  another core when it allocates it again.
- A thread that uses several categories, or batches, large sizes and segments, has at least one chunk for each combination. Pages that were
  never touched take no memory.
