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
- **Pool**: a chunk that is divided into allocations of a few fixed sizes. The memory of a single allocation is used again as
  soon as it is freed. The chunk consists of **segments**, 256 KiB by default, all allocations of a segment have one size.
- **Deferred piece**: memory of an allocation that its owner thread has freed. It waits in a list of its pool for the next allocation of the
  same size, its segment still counts it as used.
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
    api      cuw4.hpp, src/    global state, thread exit, fork, C interface
     |
    alloc    options, statistics, tla, the allocator as a whole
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
layers below it. Only the api layer has global state and `.cpp` files, everything else is header-only.

Data and functions are separated. `struct Thing` is plain data. `struct ThingView` holds a pointer to it and has the
functions. `ThingView::create` builds the object in memory provided by the caller. `file.hpp` contains declarations and
the contract, `file.impl.hpp` contains definitions.

## Where to look

| question | header |
| --- | --- |
| how memory is divided inside of a chunk | [fast_arena.hpp](../cuw4/include/cuw4/core/fast_arena.hpp) |
| how a chunk is divided into segments of equal allocations | [segment_pool.hpp](../cuw4/include/cuw4/core/segment_pool.hpp), [segment_chunk_pool.hpp](../cuw4/include/cuw4/core/segment_chunk_pool.hpp) |
| how memory returns to its owner | [retire_reclaim.hpp](../cuw4/include/cuw4/core/retire_reclaim.hpp) |
| how chunks are given out | [region_chunk_allocator.hpp](../cuw4/include/cuw4/core/region_chunk_allocator.hpp) |
| how an arena is selected | [arena_store.hpp](../cuw4/include/cuw4/arena/arena_store.hpp), [arena_list.hpp](../cuw4/include/cuw4/arena/arena_list.hpp), [step_split_bins.hpp](../cuw4/include/cuw4/arena/step_split_bins.hpp) |
| how a segment is selected | [pool_allocator.hpp](../cuw4/include/cuw4/arena/pool_allocator.hpp) |
| how allocation and free are put together | [tla_view.hpp](../cuw4/include/cuw4/alloc/tla_view.hpp) |
| what happens after the death of a thread | [tla_registry.hpp](../cuw4/include/cuw4/alloc/tla_registry.hpp), [graveyard.hpp](../cuw4/include/cuw4/core/graveyard.hpp) |
| what happens on fork | [process.hpp](../cuw4/src/process.hpp) |

## What a tla contains

```
    tla
     |-- general      small | large | pools
     |-- short term   small | large
     |-- long term    small | large | pools
     |-- huge         small | large           chunks from the second rca, if it is enabled
     |-- cached chunks
     |-- list of arenas and pools retired by other threads
     `-- statistics
```

Every category has two arena allocators. `small` serves requests whose size and alignment are both at most 16 KiB
(`size_cutoff_log2`), `large` serves the rest. They differ in their stores: `small` has a plain list and tries a few
arenas, `large` sorts arenas by the space that is left.

`general` and `long term` also have a pool allocator. It takes the requests that one of its sizes is suitable for, up to 32 KiB by default. This
is above the limit of `small` arenas, so in these two categories they get only batches. The sizes are powers of two from 32 and half-steps from
96 (96, 192, ... 24576), `max_size_log2` in the section `[pool]` of the config limits them and can turn pools off. Allocations of `short term` do not live long enough to hold
an arena, so arenas are better for them: they are faster and do not round sizes up.

There are two rcas. The main one serves all categories except `huge`. The second one, `rca_huge`, is off by default and
has its own chunk sizes and page size.

## Allocation

1. If the thread has no tla it gets one: a tla of a dead thread if there is any, otherwise a new one.
2. The category, the size and the alignment select an arena allocator or the pool allocator of the tla.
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

With pools steps 3 and 4 are different. A chunk of the rca is divided into segments, and a segment serves one size until it is empty.

```
    pool    | handles | lists | 100 bytes | 1000 bytes   | 100 bytes    | free         | ...        segments of 256 KiB
                              | o . d o . | o d o o o .  | o o o o o o  |              |            o in use, . free, d deferred
```

3. Every pool has a list of deferred pieces for every size. The tla knows the current pool of the size, its list gives the piece that was freed last.
4. If the list is empty it takes the free pieces of a segment of the same pool and size, or one piece that was never used. Segments are in no
   list: the pool knows how many pieces its segments of the size can give, and if there are any it looks through the handles for the first
   segment that has some. If the pool has nothing, the next one that has something becomes current. If there is none, a segment that
   is not in use gets the size, from any pool of the category.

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
3. If the owner is the tla of the calling thread, the size is added to the counter of the arena. If nothing in the arena
   is in use anymore, the arena is reset. The current arena of the store stays in place, any other one gives its chunk
   to the cache of the tla. The cache is limited: 64 MiB (`cache_size_log2`), or as much as the chunks in use if it is
   more. What exceeds the limit goes back to the rca, which returns the memory to the system. The size of a
   cached chunk can be limited too (`max_cached_chunk_size_log2`), by default it is not. Chunks of `[rca_huge]` have a
   separate cache with the same rule.
   In a pool the piece goes to the list of deferred ones, the segment does not know about it. The list has a limit:
   512 pieces or a half of a segment, whichever is less. A free that reaches it gives up to 32 pieces back to their
   segments, not the whole list, so no operation takes long. An empty segment can get any other size, a pool
   without used segments gives its chunk to the same cache. If all pieces of a size are either deferred or in
   segments, the segments are empty in fact and are released at once, without a walk through the list. The current
   pool of a size keeps one segment, so that nothing goes back and forth when a thread allocates and frees by
   turns. `cuw4_reclaim`, the exit of the thread and an allocation that finds no memory for a new chunk give back
   everything that is deferred or kept.
4. If the owner is another tla, the memory is retired.

```
    thread B frees memory of thread A

    arena       retired bytes += size
    tla of A    list of retired arenas <- arena, only if the arena is not there yet
                    ...
    thread A    takes the whole list, adds retired bytes of every arena to its counter
```

A pool has one level more: a piece is linked into the list of its segment, the segment into the list of the pool, and the pool into the list of
the tla. Every step is done only by whoever finds the previous list empty. The list of a segment knows its
last piece and their number, so the owner takes back all of them at once. They go to the segment and not to the list of deferred pieces.

A thread reclaims every 256 of its operations (`retired_period`) and when it needs a new arena. Every 1024 operations
(`dead_period`) it does a small part of the cleaning up after dead threads.

## What this design costs

- Memory inside of an arena is not reused piece by piece. One live allocation keeps the whole chunk, so allocations with
  different lifetimes should go to different categories. This concerns everything above 32 KiB, batches and the category `short term`.
- Pools reuse every piece, but round sizes up, by 18 % on average. An allocation from a pool costs more instructions than one from an arena.
  One live allocation keeps its segment for one size and keeps the chunk from the system. Deferred pieces keep their segments too.
- What other threads free into pools is linked through the freed memory itself, so the thread that frees writes to it, and the owner reads it from the cache of
  another core when it allocates it again.
- A thread that uses several categories, or small, large and pool sizes, has at least one chunk for each combination.
  Pages that were never touched take no memory.
