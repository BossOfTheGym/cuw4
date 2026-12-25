# Memory layout

The terms are explained in [architecture](architecture.md#terms).

## The area

Everything is in one continuous range of addresses, the **area**. It is reserved when the allocator is created. Reserved
memory is only a range of addresses. It becomes usable when it is **committed**, and takes physical memory when it is
written for the first time.

```
    | allocator | handles, links | tlas | arena shadows | regions of rca | regions of rca_huge |
    | committed at once          | committed when they are used                                 |
```

- **allocator**: options, limits, state of both rcas, the graveyard.
- **handles, links**: a handle of 128 bytes and a link of 4 bytes for every chunk that can ever exist, also links of
  tlas. If the chunk shadow is on, there is also an owner pointer per chunk.
- **tlas**: a slot per possible thread, `max_threads` in total. A slot takes 220 KiB of addresses. With the default maximum
  alignment a third of it is used, the rest is for greater alignments and is never touched.
- **arena shadows**: records of allocations, only if `arena_shadow` is on. See [diagnostics](diagnostics.md).
- **regions**: the chunks. The regions of `rca_huge` exist only if it is enabled.

The layout is computed in one place, `allocator_layout` in
[allocator.impl.hpp](../cuw4/include/cuw4/alloc/allocator.impl.hpp).

With the default config the area takes 384 GiB of addresses, almost all of them are the 6 regions of 64 GiB. About 8 MiB
are committed at once, most of this is handles that take no physical memory until their chunks are used.

## Regions

All regions of an rca have equal size, `2^region_size_log2`. Region `i` consists of chunks of the size `min_chunk_size
<< i`:

```
    region 0   2 MiB chunks    | c | c | c | c | c | c | c | c | ...    32768 chunks
    region 1   4 MiB chunks    | c     | c     | c     | c     | ...    16384
    ...
    region 5   64 MiB chunks   | c                             | ...     1024
```

The size of a region limits the total memory in chunks of one size, for all threads together. If a region is exhausted,
chunks of other sizes that fit the request are used.

A region is divided into equal parts called splits, 16 by default. Every split has its own lists of free chunks. Threads
start their search from different splits, so they rarely compete.

## From a pointer to its arena

All sizes are powers of two, so this is a subtraction and a few shifts:

```
    offset = ptr - beginning of regions
    region = offset >> region_size_log2
    chunk  = (offset mod region size) >> (min_chunk_size_log2 + region)
    handle = first handle of the region + chunk
```

The chunk handle is a `FastArena`. It has two cachelines: the first one is used by all threads, the second one only by
the owner. See [fast_arena.hpp](../cuw4/include/cuw4/core/fast_arena.hpp).

A pointer belongs to an rca if the offset is less than the size of all its regions. Both rcas are checked, the main one
first.

## Inside of a chunk

A chunk contains only allocations, there are no headers between them:

```
    | allocation | allocation | allocation | not used yet                      |
    0                                      top                                 chunk size
```

All allocations of a chunk have the same alignment. Sizes are rounded up to it, at least to 16 bytes, so there is no
other padding.

## Commit and decommit

| | private heap | shared heap |
| --- | --- | --- |
| mapping | `MAP_PRIVATE`, not accessible | `MAP_SHARED`, accessible |
| commit of a chunk | `mprotect` | nothing |
| return of a chunk to the system | `MADV_DONTNEED`, `mprotect` | `MADV_REMOVE` |

Protection of memory belongs to a process, so a shared heap cannot use it. For this reason lack of memory in a shared
heap may show itself not as a failed allocation but on the first access.

A chunk that a thread has released stays in the cache of its tla or goes to the rca. The rca returns the memory to the
system, unless `retain` is on or the chunk consists of explicit huge pages.
