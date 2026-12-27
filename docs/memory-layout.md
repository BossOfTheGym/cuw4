# Memory layout

The terms are explained in [architecture](architecture.md#terms).

## The area

Everything is in one continuous range of addresses, the **area**. It is reserved when the allocator is created. Reserved
memory is only a range of addresses. It becomes usable when it is **committed**, and takes physical memory when it is
written for the first time.

```
    | allocator | handles, links | tlas | alloc shadows | regions of rca | regions of rca_huge |
    | committed at once          | committed when they are used                                 |
```

- **allocator**: options, limits, state of both rcas, the graveyard.
- **handles, links**: a handle of 192 bytes and a link of 4 bytes for every chunk that can ever exist, also links of
  tlas. If the chunk shadow is on, there is also an owner pointer per chunk. The beginning of these arrays is not used, see
  [below](#from-a-pointer-to-its-arena-or-pool).
- **tlas**: a slot per possible thread, `max_threads` in total.
- **alloc shadows**: records of allocations, a quarter of the size of the regions, only if `alloc_shadow` is on. See [diagnostics](diagnostics.md).
- **regions**: the chunks. The regions of `rca_huge` exist only if it is enabled.

The layout is computed in one place, `allocator_layout` in
[allocator.impl.hpp](../cuw4/include/cuw4/alloc/allocator.impl.hpp).

With the default config the area takes 384 GiB of addresses, almost all of them are the 6 regions of 64 GiB. About 12 MiB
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

Besides that a region has a few slots, up to 4. A slot keeps one released chunk with its memory, ready for any thread. See
[below](#commit-and-decommit).

## From a pointer to its arena or pool

All sizes are powers of two, so this is a subtraction and a few shifts:

```
    offset = ptr - beginning of regions
    region = offset >> region_size_log2
    handle = ((offset mod region size) + region size) >> (min_chunk_size_log2 + region)
```

`handle` is an index in one array, there is a handle for every chunk. If a region has `n` chunks, the added region size becomes `n` after the
shift, so the chunks of the region have the indexes from `n` to `2n - 1`. The next region has two times less chunks, its indexes end where
these ones begin:

```
    index   0      1024       2048       4096       8192       16384      32768              65536
            | -    | region 5 | region 4 | region 3 | region 2 | region 1 | region 0         |
             unused  64 MiB     32 MiB     16 MiB     8 MiB      4 MiB      2 MiB chunks
```

There is one handle for every chunk and no gaps between regions. Only the indexes below the last region are not used, as many as it has chunks:
192 KiB of 12 MiB with the default config, nobody touches them, so they take no physical memory. If an rca has one chunk size, they are a half of the array.

The way back needs no region: the highest bit of the index tells it, the rest is the number of the chunk in the region.

The chunk handle is a `FastArena`, a `SegmentPool` or an `ArenaSegments`, the type in its first word tells which. An `ArenaSegments` leads
to the small arena:

```
    arena = ptr with the low bits cleared, segment_size_log2 of them
```

A `FastArena` and a `SegmentPool` have three cachelines: the first one is only read, by all threads, the second one is used only by the
owner, the third one is written by threads that free memory of others. See [chunk_handle.hpp](../cuw4/include/cuw4/core/chunk_handle.hpp),
[fast_arena.hpp](../cuw4/include/cuw4/core/fast_arena.hpp) and [segment_pool.hpp](../cuw4/include/cuw4/core/segment_pool.hpp).

A pointer belongs to an rca if the offset is less than the size of all its regions. Both rcas are checked, the main one
first.

## Inside of a chunk

The chunk of an arena contains only allocations, there are no headers between them:

```
    | allocation | padding | allocation | allocation | not used yet            |
    0                                                top                       chunk size
```

Sizes are rounded up to 32 bytes. Padding appears only where an alignment requires it.

The chunk with arenas in segments, `[segment_arena]`, consists of segments of `segment_size_log2`, 64 KiB by default. Each has its handle at
the beginning, a `FastArena` of 192 bytes:

```
    | handle | allocations ...  | handle | allocations ...  | ... |
    0                           64 KiB                            2 MiB
```

A segment is not touched until it is used for the first time.

The chunk of a pool is divided into segments too, `segment_size_log2` of `[pool]`, 256 KiB by default. Their handles are at the beginning of
the chunk, 256 bytes each, 2 KiB in a chunk of 2 MiB:

```
    | handles | segment 0 (the rest of it) | segment 1            | ... | segment 7            |
    0                                      256 KiB                                             2 MiB

    segment = offset in the chunk >> segment_size_log2
    piece   = offset in the segment / size
```

All pieces of a segment have one size. They are aligned to it, or to a third of it if the size is not a power of two. So a power of
two needs no padding for its alignment. The first 8 bytes of a free piece are a link to the next one.

## Commit and decommit

| | private heap | shared heap |
| --- | --- | --- |
| mapping | `MAP_PRIVATE`, not accessible | `MAP_SHARED`, accessible |
| commit of a chunk | `mprotect` | nothing |
| return of a chunk to the system | `MADV_DONTNEED`, `mprotect` | `MADV_REMOVE` |

Protection of memory belongs to a process, so a shared heap cannot use it. For this reason lack of memory in a shared
heap may show itself not as a failed allocation but on the first access.

A chunk that a thread has released stays in the cache of its tla or, if it does not fit there, goes to the rca. The rca puts it into an empty
slot of its region. If there is none, the rca returns the memory to the system, unless `retain` is on or the chunk consists of explicit huge
pages.

Whoever needs a chunk looks into the slots first. The chunk is taken with one atomic exchange, as it is: nothing is committed, and there are no
page faults. The number of slots depends on the size of chunks and on `region_cache_size_log2`. With the default 24:

| chunks | 2 MiB | 4 MiB | 8 MiB | 16 MiB | 32 MiB and more |
| --- | --- | --- | --- | --- | --- |
| slots | 4 | 4 | 2 | 1 | 0 |

So at most 56 MiB stay there, for all threads together, and a quarter more if the allocation shadow is on. `cuw4_reclaim` returns them to the
system. In the statistics these chunks are `committed` but not `used`. With `retain = on` slots are not used: all released chunks stay committed
in the lists, where threads do not compete.
