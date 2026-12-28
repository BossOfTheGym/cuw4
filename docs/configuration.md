# Configuration

The environment variable `CUW4_CONFIG` contains the path to a config file:

```sh
CUW4_CONFIG=/path/to/cuw4.conf ./program
```

[cuw4.conf](../cuw4.conf) in the root of the repository lists all keys with their defaults, limits and explanations. A
copy with the defaults of the build is installed to `share/doc/cuw4`. Copy it, or write only the keys you want to change.

- The file is read once, by the first call that needs it or by the first fork. A forked child does not read it again.
- Without the variable all values are default. The variable is ignored in setuid programs.
- There is no way to set options from the code. Defaults can be changed when the library is [built](#build-time-config).

## Format

```ini
# comment, takes a whole line
[allocator]
heap_sharing = shared
max_threads = 256
```

Spaces around `=` are required. Names that end with `_log2` are powers of two: `21` means 2 MiB.

Mistakes are never fatal. They are reported to stderr:

- a malformed line, an unknown key or a value that cannot be parsed is ignored;
- if values of a section are out of limits or contradict each other, the whole section is replaced by its defaults;
- if `[pool]` does not fit `[rca]` and `[allocator]`, and its defaults do not fit them either, pools are turned off. This happens to a
  config without `[pool]` if chunks are smaller than 512 KiB: set `max_size_log2` too, for example 15 for chunks of 256 KiB, and `segment_size_log2`
  if they are even smaller. The same with `[segment_arena]` if chunks are smaller than 64 KiB.

```
cuw4: warning: bad.conf:3: malformed line, expected key = value
cuw4: warning: options: section [allocator] is replaced by its defaults: max_threads is not in [1, 1048576]
```

## What to change

| goal | keys |
| --- | --- |
| share the heap with forked children | `[allocator] heap_sharing = shared` |
| allocations bigger than 64 MiB | `[rca] max_chunk_size_log2`, up to 30 (1 GiB) |
| alignment greater than 4096 | `[allocator] max_alignment_log2`, up to the smallest chunk, also `segment_size_log2` of `[segment_arena]` above 64 KiB and of `[pool]` above 256 KiB |
| more threads | `[allocator] max_threads` |
| less reserved address space | `[rca] region_size_log2` |
| more memory in chunks of one size | `[rca] region_size_log2`, up to 42 |
| less memory kept by threads | `[allocator] cache_size_log2`, zero turns the cache off, see [benchmarks](benchmarks.md) for the price |
| no unused memory kept for all threads | `[rca] region_cache_size_log2 = 0`, by default up to 56 MiB, see [memory layout](memory-layout.md#commit-and-decommit) |
| big chunks not kept by threads | `[allocator] max_cached_chunk_size_log2` |
| memory freed by other threads comes back sooner | `[reclaim] retired_period` |
| faster if objects of 32 - 256 KiB are freed in the reverse order or by another thread | `[pool] max_size_log2 = 15`, see [below](#limit-of-pools) |
| no pools, `cuw4_alloc` and `cuw4_alloc_long_term` use only arenas | `[pool] max_size_log2 = 0` |
| short-term allocations in arenas of whole chunks | `[segment_arena] max_size_log2 = 0`, see [below](#short-term-allocations) |
| find an error in the program | `[diagnostics]`, see [diagnostics](diagnostics.md) |

There can be at most 8 chunk sizes: `max_chunk_size_log2 - min_chunk_size_log2` is at most 7. A region must have at
least one chunk of the greatest size per split: `region_size_log2` is at least `max_chunk_size_log2 + splits_log2`.

## Limit of pools

Memory of a single object is reused only in pools. An arena is reused when everything in it is freed, so objects of random lifetimes hold
several times more memory than is in use. By default pools take everything up to 256 KiB, `max_size_log2` is 18. It is the limit of all sizes, half-steps included.
MiB of resident memory for 64 MiB of objects, one thread:

| `max_size_log2` | 12 | 13 | 14 | 16 | 17 | 18 | glibc |
| --- | --- | --- | --- | --- | --- | --- | --- |
| objects of 1 - 16 KiB | 398 | 280 | 84 | 84 | 86 | 86 | 67 |
| objects of 16 B - 256 KiB | 316 | 310 | 296 | 238 | 186 | 112 | 81 |

The limit was 15 before, 262 MiB in the second row. Objects of 32 - 256 KiB that die in random order are also much faster in pools, but slower if the last
allocated one is freed first or if another thread frees them. The numbers are in `plan/DESIGN.md`, "limit of 256 KiB". Every size in use takes at least one segment of 256 KiB from the address space of a chunk, but only the pages that are touched, or
whole huge pages of 2 MiB if the system gives them to every program.

Bigger segments are of no use: small objects do not become faster, and threads that start and exit become slower, `thread-churn` with 12 threads by 28 % with
`segment_size_log2 = 19` and by 60 % with 20. With 20 a thread that has a few objects of every size takes 20 MiB instead of 8 with transparent huge pages.

## Short-term allocations

`cuw4_alloc_short_term` takes memory from arenas in segments of 64 KiB, `[segment_arena]`. An arena is used again when everything in it is
freed. Requests above `max_size_log2` go to usual arenas, which take a chunk of 2 MiB or more each. `max_size_log2 = 0` sends all of them
there.

`segment_size_log2` is a compromise. A bigger segment is changed less often, but it is empty later, so more memory is walked through and one
object that lives long after all keeps more of it. With 256 KiB small objects are as fast as with 64 KiB or a few percent faster. Objects of
1 - 16 KiB are slower with several threads, and if one of 1000 objects lives long, 170 MiB are held instead of 64. The numbers are in
[DESIGN](../plan/DESIGN.md), stage 24.

## Huge pages

`cuw4_alloc_huge` takes chunks from a second chunk allocator, which is configured in `[rca_huge]` and is off by default.
The page size of the main one cannot be changed. `page_size_log2` of the second one selects the pages:

| value | pages | heap |
| --- | --- | --- |
| 12 | regular | any |
| 21 | transparent huge pages, 2 MiB | any |
| other, for example 30 | explicit huge pages (hugetlb) | shared |

- **Transparent huge pages** are only a request, the system may use regular ones. For a shared heap it depends on
  `/sys/kernel/mm/transparent_hugepage/shmem_enabled`, for a private one on `enabled` in the same directory.
- **Explicit huge pages** come from a pool that the administrator has to fill. `cuw4_huge_page_sizes` returns the sizes
  the system supports, but not the number of free pages.
  - The heap is private or the size is not supported: regular pages are used instead, without a warning.
  - The size is supported but the pool has no free pages: `cuw4_alloc_huge` returns a null pointer.
  - Chunks are never returned to the pool while the heap exists.
  - This mode was never tested with a real pool of free pages.

By default all chunks of `[rca_huge]` are 1 GiB, even if the allocation is small. A thread does not keep unused chunks of
this section if the smallest one is bigger than `cache_size_log2`, so by default it keeps none. Example with transparent huge pages
and chunks from 2 MiB to 64 MiB. Both limits have to be set, otherwise there are more than 8 chunk sizes and the section
is rejected:

```ini
[rca_huge]
enabled = on
page_size_log2 = 21
min_chunk_size_log2 = 21
max_chunk_size_log2 = 26
```

## Build-time config

Every default can be set when the library is built, `CUW4_<SECTION>_<KEY>` stands for `key` in `[section]`:

```sh
cmake -B build -DCUW4_ALLOCATOR_MAX_THREADS=4096 -DCUW4_RCA_RETAIN=on
```

The config file still overrides the defaults. The values have the same format and limits as in the file, but an invalid one
stops cmake or the compiler. There are also constants that cannot be changed later:

| variable | standard value | meaning |
| --- | --- | --- |
| `CUW4_CONFIG_VARIABLE` | `CUW4_CONFIG` | name of the environment variable with the path to the config file |
| `CUW4_MIN_CHUNK_SIZE_LOG2` | 14 | the least allowed `min_chunk_size_log2`, defaults of `size_cutoff_log2` and `max_alignment_log2` must not exceed it |
| `CUW4_MAX_REGION_SIZE_LOG2` | 42 | the greatest allowed `region_size_log2`, can only be reduced |
| `CUW4_ARENA_LIST_PROBES` | 4 | arenas tried before a small allocation takes a new one |
| `CUW4_CHUNK_SHARE_LOG2` | 6 | a new chunk takes at most this part of the memory of its category, 6 is 1/64 |
| `CUW4_GRAVEYARD_SLOTS` | 16 | places for tlas of dead threads that are taken with one atomic operation, up to 4096 |

An empty value stands for the standard one. Limits in the comments of `cuw4.conf` are written for the standard constants.
