# Architecture

## Terms

- **Chunk**: a block of memory whose size is a power of two, 2 MiB to 64 MiB by default. A chunk is aligned to its size.
  Memory is requested from the system and returned to it only in chunks.
- **Region chunk allocator (rca)**: the source of chunks, shared by all threads. It has a **region** of address space
  for every chunk size. Chunks of region `i` have the size `min_chunk_size << i`.
- **Chunk handle**: 128 bytes of metadata that belong to a chunk but are stored outside of it. Not to be confused with
  `cuw4_handle` of the public interface, which is a pointer with a size and an alignment.
- **Arena**: a chunk that is being divided into allocations, one after another. Allocation moves a pointer called `top`.
  Free only adds the size to a counter. When everything allocated has been freed, the arena starts from the beginning.
- **Arena store**: a set of arenas and a policy that selects one of them for a request.
- **Arena allocator**: operations of allocation and free over an arena store.
- **Thread local allocator (tla)**: the arenas and the unused chunks of one thread. It lives in shared memory, not in
  thread local storage, and may outlive its thread and pass to another one. It is the **owner** of its chunks.
- **Retire**: to free memory that belongs to a tla of another thread. The amount is left at the arena, the owner takes
  it back later. Taking it back is called **reclaim**.
- **Graveyard**: a place for tlas whose threads are dead but whose memory is still in use.
- **Category**: a separate set of arenas in every tla. Allocations of different categories never share a chunk.

## Layers

```
    api      cuw4.hpp, src/    global state, thread exit, fork, C interface
     |
    alloc    options, statistics, tla, the allocator as a whole
     |
    arena    arena stores and the arena allocator
     |
    core     rca, arena, retire-reclaim, graveyard, pool of tlas, records for diagnostics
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
| how a chunk is divided into segments of equal allocations, not used by the allocator yet | [segment_pool.hpp](../cuw4/include/cuw4/core/segment_pool.hpp), [segment_chunk_pool.hpp](../cuw4/include/cuw4/core/segment_chunk_pool.hpp) |
| how memory returns to its owner | [retire_reclaim.hpp](../cuw4/include/cuw4/core/retire_reclaim.hpp) |
| how chunks are given out | [region_chunk_allocator.hpp](../cuw4/include/cuw4/core/region_chunk_allocator.hpp) |
| how an arena is selected | [arena_store.hpp](../cuw4/include/cuw4/arena/arena_store.hpp), [arena_list.hpp](../cuw4/include/cuw4/arena/arena_list.hpp), [step_split_bins.hpp](../cuw4/include/cuw4/arena/step_split_bins.hpp) |
| how allocation and free are put together | [tla_view.hpp](../cuw4/include/cuw4/alloc/tla_view.hpp) |
| what happens after the death of a thread | [tla_registry.hpp](../cuw4/include/cuw4/alloc/tla_registry.hpp), [graveyard.hpp](../cuw4/include/cuw4/core/graveyard.hpp) |
| what happens on fork | [process.hpp](../cuw4/src/process.hpp) |

## What a tla contains

```
    tla
     |-- general      small | large
     |-- short term   small | large
     |-- long term    small | large
     |-- huge         small | large        chunks from the second rca, if it is enabled
     |-- cached chunks
     |-- list of arenas retired by other threads
     `-- statistics
```

Every category has two arena allocators. `small` serves requests whose size and alignment are both at most 16 KiB
(`size_cutoff_log2`), `large` serves the rest. They differ in their stores: `small` has a plain list and tries a few
arenas, `large` sorts arenas by the space that is left.

There are two rcas. The main one serves all categories except `huge`. The second one, `rca_huge`, is off by default and
has its own chunk sizes and page size.

## Allocation

1. If the thread has no tla it gets one: a tla of a dead thread if there is any, otherwise a new one.
2. The category, the size and the alignment select an arena allocator of the tla.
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

## Batch

`cuw4_alloc_batch(count, size, alignment)` allocates one block for the whole batch in the way described above, then the
arena divides it:

```
    | piece | gap | piece | gap | piece |        distance = size rounded up to the greater of the alignment and 32
```

Gaps are counted as freed at once. Afterwards nothing remembers the batch: a piece is a usual allocation, it is freed and
counted in the statistics separately. Pieces that are freed do not make room for anything until the whole arena is freed,
this is the same for all allocations.

A batch has to fit into one chunk. Without diagnostics its price does not depend on the count.

## Free

1. The address tells which rca the pointer belongs to, which chunk it is in, and where the chunk handle is. See [memory
   layout](memory-layout.md).
2. The chunk handle tells the owner of the chunk and the arena allocator that the arena belongs to.
3. If the owner is the tla of the calling thread, the size is added to the counter of the arena. If nothing in the arena
   is in use anymore, the arena is reset. The current arena of the store stays in place, any other one gives its chunk
   to the cache of the tla. The cache is limited: 64 MiB (`cache_size_log2`), or as much as the chunks in use if it is
   more. What exceeds the limit goes back to the rca, which returns the memory to the system. The size of a
   cached chunk can be limited too (`max_cached_chunk_size_log2`), by default it is not. Chunks of `[rca_huge]` have a
   separate cache with the same rule.
4. If the owner is another tla, the memory is retired.

```
    thread B frees memory of thread A

    arena       retired bytes += size
    tla of A    list of retired arenas <- arena, only if the arena is not there yet
                    ...
    thread A    takes the whole list, adds retired bytes of every arena to its counter
```

A thread reclaims every 64 of its operations (`retired_period`) and when it needs a new arena. Every 1024 operations
(`dead_period`) it does a small part of the cleaning up after dead threads.

## What this design costs

- Memory inside of an arena is not reused piece by piece. One live allocation keeps the whole chunk, so allocations with
  different lifetimes should go to different categories.
- A thread that uses several categories, or both small and large sizes, has at least one chunk for each combination.
  Pages that were never touched take no memory.
