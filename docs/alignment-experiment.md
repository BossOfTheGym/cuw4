# Experiment: arenas divided by alignment

In cuw4 an arena serves any alignment: `top` moves to the next aligned address and the skipped bytes count as freed. In
cuw3 an arena serves one alignment and rounds sizes up to it. This branch does it the way of cuw3, everything else is
the same as in `master`. It is not meant to be merged.

**Result: keep the current design.** The division is slower or equal in speed in all scenarios but one, and takes more
memory in most scenarios with several alignments. It takes 2 - 7 % less memory if objects are small and their sizes are
multiples of their alignments, but operations of a single thread are 1.4 times slower there.

## What was changed

- An arena stores its alignment. `allocate(size)` rounds the size up to it, so `top` is always aligned and there is no
  padding.
- A tla has a separate `ArenaList` and a separate `StepSplitBins` for every alignment. The alignment is not a part of
  the type of an arena, the header has no place for it.
- Statistics count sizes rounded up to the alignment.

Differences from cuw3:

- The number of alignments follows from `max_alignment_log2`, it is 9 by default (16 B - 4 KiB).
- The large allocator keeps its 121 bins for every alignment. The bins depend on sizes, not on alignments, and another
  number of them would make the comparison unfair.
- An empty current arena keeps its chunk, as in `master`. cuw3 gives every empty arena back. Here it means up to one
  idle chunk per category, kind and alignment. They are given up if there are no chunks left, or by `cuw4_reclaim`.

A tla initializes about 72 KiB instead of 8 - 12 KiB and takes about 220 KiB of addresses.

Tests of padding were replaced by tests of rounding. Two tests had to be adapted, because the same work takes more
memory:

- `StressKill` uses 3 heaps with 10 rounds each instead of one with 30. A killed thread leaves the chunks of all its
  alignments, and the heap of 128 MiB was exhausted in 5 of 8 runs. `master` passes with one heap.
- `ApiMalloc` with `[rca_huge]` uses chunks of 32 MiB instead of 1 GiB. With asan the test was killed, by the memory
  limit of 3 GiB (signal 9). That it was the limit follows from the config, it was not measured.

## How it was measured

- AMD Ryzen 9 5900X, 12 cores, 31 GiB of memory, Linux 7.3.4, transparent huge pages `always`, governor `powersave`
- gcc 16.2.1, `-O3 -DNDEBUG`, `CUW4_ENABLE_CHECKS=OFF` for both versions
- `master` is `2fc7759`, the branch is `3e53efc`, cuw3 is `b5f1cfa`, glibc 2.44, libtcmalloc_minimal 4.6.10
- 2026-12-25, 22 minutes, everything in a cgroup with 9 GiB of memory. It is a desktop with an open browser. The load
  average before the two runs was 1.4 and 3.3, it still contained the builds and the previous run

```
git worktree add ../cuw4-master 2fc7759
cmake -S ../cuw4-master -B build-master -DCMAKE_BUILD_TYPE=Release -DCUW4_BUILD_TESTS=OFF -DCUW4_ENABLE_CHECKS=OFF
cmake --build build-master -j
MASTER="--extra master=$PWD/build-master/cuw4/libcuw4.so"

benchmarks/run.py full $MASTER --threads 4,12 --duration 400 --speed-repeat 8 --memory-repeat 4 \
    --allocators '^(cuw4|master|glibc|tcmalloc)$'
benchmarks/run.py full $MASTER --cuw3 <sources of cuw3> --threads 4 --duration 300 --speed-repeat 5 --memory-repeat 2 \
    --filter 'align|^small-random$|^mixed-random$|^small-replacement$' --allocators '^(cuw4|master|cuw3)$'
```

Column `cuw4` of the script is the branch. The numbers of cuw3 are from the second run, the rest is from the first one.
Both versions of cuw4 gave the same picture in both runs.

The benchmarks had only two scenarios with alignments. These were added, they work with any allocator:

- `simd`: alignments of 16, 32 and 64 B
- `any`: 16 B - 4 KiB, does not depend on the size. The worst case for the division, a small object may take a page
- `natural`: the same, but not greater than the size
- `typed`: natural, and the size is a multiple of the alignment, as `sizeof` in C++. The best case for the division:
  rounding costs nothing, while a shifted `top` still leaves gaps. Such code is common, this is the scenario to look at
- `align-few-objects`: 8 threads with 64 objects each, shows the cost of idle chunks

## Speed

Nanoseconds to allocate an object, write to it and free it. `~`: the ranges of the two versions overlap without the best
and the worst run of each, so there is no reliable difference.

| scenario | branch | master | difference | cuw3 | glibc | tcmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| small-pair | 19.1 | 17.1 | +11 % | - | 12.4 | 12.8 |
| small-lifo | 17.5 | 16.3 | +7 % | - | 25.7 | 12.0 |
| small-fifo | 17.4 | 16.4 | +7 % | - | 26.5 | 12.2 |
| small-random | 25.9 | 22.5 | +15 % | 34.6 | 23.7 | 17.3 |
| small-random-big-heap | 84.8 | 64.1 | +32 % | - | 67.0 | 49.9 |
| small-align64 | 26.3 | 23.1 | +14 % | 34.6 | 82.8 | 17.7 |
| small-align-any | 63.1 | 50.3 | +25 % | 122 | 93.4 | 21.3 |
| small-align-simd | 27.3 | 22.3 | +23 % | 41.1 | 49.9 | 22.5 |
| small-align-natural | 35.8 | 24.1 | +49 % | 46.0 | 66.1 | 23.5 |
| small-align-typed | 35.5 | 25.5 | +39 % | 46.5 | 36.5 | 23.6 |
| small-align-pair | 18.8 | 17.1 | +10 % | 36.3 | 14.3 | 14.8 |
| small-align-lifo | 18.0 | 17.4 | +3 % | 902 | 98.3 | 15.6 |
| medium-lifo | 70.9 | 70.7 | 0 % ~ | - | 27067 | 113 |
| medium-fifo | 70.7 | 70.1 | +1 % ~ | - | 27214 | 113 |
| medium-random | 189 | 180 | +5 % | - | 357 | 123 |
| medium-random-written | 4764 | 4757 | 0 % ~ | - | 1622 | 2437 |
| mixed-lifo | 41.4 | 40.2 | +3 % ~ | - | 4396 | 47.0 |
| mixed-fifo | 41.3 | 40.0 | +3 % ~ | - | 801 | 46.8 |
| mixed-random | 99.8 | 94.3 | +6 % | 619 | 133 | 43.5 |
| mixed-align-natural | 108 | 97.2 | +11 % | 1034 | 186 | 44.8 |
| mixed-align-typed | 109 | 95.4 | +14 % | 1034 | 169 | 44.8 |
| large-random | 29809 | 29750 | 0 % ~ | - | 96791 | 9386 |
| thread-churn | 72.9 | 70.9 | +3 % | - | 74.6 | 64.1 |

Several threads, ns that every thread spends:

| threads, scenario | branch | master | difference | cuw3 | glibc | tcmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 4, small-random | 65.6 | 64.9 | +1 % ~ | 67.2 | 27.7 | 20.3 |
| 4, small-align-any | 128 | 108 | +18 % | 245 | 118 | 26.8 |
| 4, small-align-simd | 71.0 | 67.9 | +5 % | 83.1 | 52.1 | 23.9 |
| 4, small-align-typed | 101 | 82.4 | +22 % | 110 | 37.7 | 25.0 |
| 4, medium-random | 411 | 405 | +1 % | - | 514 | 226 |
| 4, mixed-random | 176 | 169 | +4 % | 2007 | 144 | 121 |
| 4, mixed-align-natural | 193 | 183 | +6 % | 4263 | 249 | 125 |
| 4, mixed-align-typed | 193 | 189 | +2 % | 4267 | 222 | 124 |
| 4, small-pipe | 42.2 | 39.1 | +8 % | - | 287 | 79.9 |
| 4, mixed-pipe | 40.5 | 42.2 | -4 % | - | 1778 | 240 |
| 4, small-exchange | 66.8 | 66.0 | +1 % | - | 32.2 | 28.8 |
| 4, mixed-exchange | 200 | 189 | +6 % | - | 470 | 48.6 |
| 4, thread-churn | 121 | 119 | +1 % | - | 159 | 96.8 |
| 12, small-random | 197 | 197 | 0 % ~ | - | 27.1 | 32.4 |
| 12, small-align-any | 260 | 252 | +3 % | - | 171 | 57.7 |
| 12, small-align-simd | 208 | 205 | +1 % ~ | - | 55.4 | 36.3 |
| 12, small-align-typed | 221 | 219 | +1 % ~ | - | 43.0 | 37.6 |
| 12, medium-random | 1086 | 1086 | 0 % ~ | - | 869 | 4448 |
| 12, mixed-random | 408 | 399 | +2 % | - | 184 | 1568 |
| 12, mixed-align-natural | 439 | 427 | +3 % | - | 395 | 1546 |
| 12, mixed-align-typed | 436 | 436 | 0 % ~ | - | 384 | 1550 |
| 12, small-pipe | 47.2 | 40.8 | +16 % ~ | - | 302 | 389 |
| 12, mixed-pipe | 43.9 | 45.7 | -4 % | - | 2093 | 1503 |
| 12, small-exchange | 240 | 233 | +3 % ~ | - | 116 | 109 |
| 12, mixed-exchange | 473 | 473 | 0 % ~ | - | 1158 | 1089 |
| 12, thread-churn | 289 | 289 | 0 % ~ | - | 399 | 328 |

## Memory

Peak resident memory in MiB, the live size is about 64 - 74 MiB, except for `align-few-objects` with 0.1 MiB. The last
two columns are the resident memory after everything was freed, but before `cuw4_reclaim`.

| scenario | branch | master | difference | cuw3 | glibc | tcmalloc | branch, all freed | master, all freed |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| small-replacement | 776 | 776 | 0 % | 1026 | 69.4 | 71.8 | 78.3 | 78.2 |
| mixed-replacement | 328 | 328 | 0 % | - | 81.9 | 95.1 | 76.3 | 76.2 |
| waves | 220 | 220 | 0 % | - | 126 | 130 | 74.3 | 74.2 |
| lifetimes | 4224 | 4224 | 0 % | - | 68.5 | 69.9 | 126 | 126 |
| remote-free | 537 | 536 | 0 % | - | 71.5 | 76.5 | 481 | 480 |
| dead-threads | 155 | 155 | 0 % | - | 73.6 | 82.7 | 25.2 | 24.6 |
| align-growth | 284 | 216 | +31 % | 282 | 121 | 274 | 102 | 72.2 |
| align-growth-natural | 80.3 | 76.2 | +5 % | 82.4 | 70.0 | 75.6 | 80.3 | 70.2 |
| align-growth-typed | 80.3 | 82.2 | -2 % | 82.4 | 82.1 | 75.6 | 80.3 | 70.2 |
| align-simd-replacement | 824 | 808 | +2 % | 1120 | 79.1 | 73.7 | 90.3 | 78.2 |
| align-any-replacement | 3080 | 2440 | +26 % | 3518 | 397 | 280 | 742 | 102 |
| align-natural-replacement | 392 | 336 | +17 % | 902 | 85.3 | 95.2 | 132 | 76.2 |
| align-typed-replacement | 392 | 328 | +20 % | 902 | 82.2 | 95.1 | 132 | 74.2 |
| align-small-typed-replacement | 872 | 936 | -7 % | 1296 | 109 | 77.5 | 130 | 86.2 |
| align-few-objects | 173 | 34.3 | +404 % | 524 | 8.1 | 1.7 | 153 | 28.3 |

## Explanation

Measured:

- **The order of allocations is the same for both versions when there is one alignment**: a trace of 3 million
  operations gave the same addresses. So differences in scenarios without alignments come from the code, not from the
  placement.
- **The branch executes about 25 instructions more per replacement** in `small-random` (290 against 265), with the same
  number of cache misses. It has to find the store by the alignment and to round to an alignment that is not a constant.
- **This number of instructions is enough to explain the slowdown with one alignment.** 24 `nop` per replacement were
  added to `master`: `small-random` went from 22.0 to 24.5 ns (the branch: 25.0), `small-random-big-heap` from 64 to 82
  ns (the branch: 86). Medians of 3 runs of 300 ms.
- The first version of the branch was slower, it used `bsr`, searched for the store on every free and passed the view
  through memory. This was fixed before the final run.
- With 12 threads the differences are within 4 %, except for `small-pipe`. Its results are unstable, from 23 to 43 ns
  for the same version with 4 threads.
- `mixed-pipe` is the only scenario where the branch is faster, by 4 %. The reason is not known.
- `align-few-objects` is 8 threads x 9 alignments x 2 MiB = 144 MiB of chunks, and 173 MiB were resident.

Guesses:

- A few instructions cost that much when objects are not in the cache because the processor sees about 256 instructions
  ahead. A replacement takes about as many, so with a few more the next cache miss starts only after the previous one.
  If this is right, any other change of the hot path has the same effect, and it is worth removing instructions from
  `master` too.
- `small-align-natural` and `small-align-typed` lose more than `small-random`, though the code is the same. New objects
  are written in up to 7 places of memory by turns instead of one, so more of them are not in the cache.
- `any` takes more memory because rounding costs more than padding when the size is less than the alignment: 16 B
  aligned to 4 KiB take 4 KiB, while the padding is about 2 KiB on average.
- When objects are replaced, more memory is held because every alignment has its own partly filled chunks. The bigger
  the chunk, the more of it waits for the last object. The size of a chunk depends on the memory of the whole category,
  so an alignment that is used rarely gets big chunks too.

## Recommendation

Keep the current design:

- The division makes operations with small objects 3 - 49 % slower in one thread, even if there is only one alignment.
  It gives nothing back except for 4 % in `mixed-pipe`.
- It takes 17 - 31 % more memory with mixed sizes or with alignments that do not depend on the size. Threads that use
  many alignments and few objects take 5 times more.
- With `[rca_huge]` and its default chunks of 1 GiB the division needs a chunk of 1 GiB for every alignment in use. This
  follows from the design, it was not measured.

What speaks for the division is `align-small-typed-replacement`: 7 % less memory at the peak, but only 2 % after trim.
It is not worth the price above.

No part of the division looks worth taking. Its advantage exists only for small objects, and that is where the speed
suffers most. A variant with two groups of alignments, or with only the small allocator divided, was **not measured**:
this is a conclusion from the tables.

Not checked: other processors, transparent huge pages switched off (idle chunks would then cost less, since a chunk is
not resident until it is used), real programs, loss of memory per killed thread in a heap of a usual size.
