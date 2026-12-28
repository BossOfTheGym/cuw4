# Benchmarks

The tables are from one full run of all scenarios in the night of 2026-12-28, nothing was selected. Two changes were made after it, their numbers are in
[After this run](#after-this-run). In short:

- **Small objects** scale: 26.7 ns with one thread and 29.4 with 12 if they die in random order. In one thread tcmalloc is 1.4 - 1.7 times faster.
- **Medium and mixed sizes**: cuw4 is the fastest one, for mixed sizes together with tcmalloc, if they die in the order of allocation or in the reverse one, and the fastest one if one
  thread of a pair frees what another one allocates.
- **Memory**: 1.2 - 1.4 times more than is in use in most scenarios, others 1.1 - 1.7. In this run objects above 32 KiB were an exception, 4 times. They are not anymore.
- **Weak places**: small objects in one thread, threads that exchange objects, objects of megabytes.

The results of the version without pools, together with cuw3, are in the history: `git show 123d0db:docs/benchmarks.md`.

## Environment

- AMD Ryzen 9 5900X, 12 cores, 24 logical cpus, 2 x 32 MiB of L3 cache, 31 GiB of memory
- Linux 7.3.4 (Manjaro), transparent huge pages: `always`, governor `powersave` (amd-pstate-epp, balance_performance), frequencies were not fixed
- gcc 16.2.1, `-O3 -DNDEBUG`
- cuw4 `123d0db`: pools up to 32 KiB, arenas in segments for short-term allocations. glibc 2.44, tcmalloc is libtcmalloc_minimal 4.6.10 of gperftools, google-tcmalloc is the one
  with caches per cpu, libtbbmalloc 2.20
- this is a desktop: a browser was open. Every scenario waited until the machine was idle

## How to reproduce

```
benchmarks/run.py full
```

It has no column for google-tcmalloc: the library is not in the system, it was built separately. `cuw4` is built with `CUW4_ENABLE_CHECKS=OFF`, `cuw4+checks` with `ON`, which is
the default of the project. To limit the memory, put `systemd-run --user --scope -p MemoryMax=9G -p MemorySwapMax=0 -p OOMPolicy=continue` before the command. Without
`OOMPolicy=continue` the first benchmark that exceeds the limit ends the whole run.

## Speed

Nanoseconds that a thread spends to allocate one object, write to it and free it, less is better. If the number does not grow with the number of threads, the allocator scales
perfectly. Every cacheline is written in `tiny-*`, `small-*`, `moderate-*` and `thread-churn`, every page (4 KiB) in others if not said otherwise. 10 runs of 500 ms after a
warm-up, threads are pinned to cpus. A cell is the median, the minimum and the maximum follow in brackets if they differ from it by more than 5 %.

- `tiny-random`: 16 - 64 B, 10000 objects, a random one is replaced
- `small-pair`: 16 B - 1 KiB, free right after allocation
- `small-lifo`: 16 B - 1 KiB, 1024 objects, last allocated is freed first
- `small-fifo`: 16 B - 1 KiB, 1024 objects, first allocated is freed first
- `small-request-100`: 16 B - 1 KiB, 100 objects, first allocated is freed first
- `small-request-1000`: 16 B - 1 KiB, 1000 objects, first allocated is freed first
- `small-request-10000`: 16 B - 1 KiB, 10000 objects, first allocated is freed first
- `small-random`: 16 B - 1 KiB, 10000 objects, a random one is replaced
- `small-random-big-heap`: 16 B - 1 KiB, 200000 objects, a random one is replaced
- `small-align64`: 16 B - 1 KiB aligned to 64 B, 10000 objects, a random one is replaced
- `small-align-any`: 16 B - 1 KiB aligned to 16 B - 4 KiB, 10000 objects, a random one is replaced
- `small-lifetimes`: 16 B - 1 KiB, 63 of 64 allocations replace a random one of 1024 short-lived objects, the others a random one of 1024 long-lived objects
- `moderate-random`: 1 - 16 KiB, 500 objects, a random one is replaced
- `medium-lifo`: 16 - 256 KiB, 64 objects, last allocated is freed first
- `medium-fifo`: 16 - 256 KiB, 64 objects, first allocated is freed first
- `medium-random`: 16 - 256 KiB, 256 objects, a random one is replaced
- `medium-random-written`: the same, but every cacheline is written
- `mixed-lifo`: 16 B - 256 KiB, 1024 objects, last allocated is freed first
- `mixed-fifo`: 16 B - 256 KiB, 1024 objects, first allocated is freed first
- `mixed-random`: 16 B - 256 KiB, 2000 objects, a random one is replaced
- `large-random`: 1 - 16 MiB, 8 objects, a random one is replaced
- `small-pipe`: 16 B - 1 KiB, one thread of a pair allocates, another one frees
- `mixed-pipe`: 16 B - 256 KiB, one thread of a pair allocates, another one frees
- `small-fan-out`: 16 B - 1 KiB, one thread allocates, all the others free, neighbouring objects at the same time; the mean time to allocate an object plus the mean time to free it, without waiting for objects
- `small-exchange`: 16 B - 1 KiB, 1000 objects per thread, any thread replaces any object
- `mixed-exchange`: 16 B - 256 KiB, 1000 objects per thread, any thread replaces any object
- `thread-churn`: 16 B - 1 KiB, threads that replace 512 objects, a half was allocated by the previous thread; includes creation of a thread

### 1 thread

| ns | cuw4 | cuw4+checks | glibc | tcmalloc | google-tcmalloc | tbbmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| tiny-random | 16.4 | 22.2 | 14.3 | 9.6 (9.4-11.8) | 11.0 | 22.8 |
| small-pair | 18.3 (18.3-19.7) | 22.8 | 12.0 (11.9-12.6) | 12.3 (12.3-13.8) | 13.0 | 21.8 (21.7-23.1) |
| small-lifo | 17.4 (17.3-18.4) | 22.1 | 25.3 (25.0-26.7) | 12.1 (11.7-13.0) | 17.2 | 22.8 |
| small-fifo | 17.5 | 22.2 | 25.7 | 11.8 (11.7-15.1) | 17.1 | 22.4 (22.3-23.7) |
| small-request-100 | 18.0 (18.0-19.3) | 22.5 | 11.6 | 11.5 (11.4-12.9) | 13.4 | 22.6 |
| small-request-1000 | 17.5 (17.3-18.4) | 22.1 | 25.4 | 11.9 (11.7-13.2) | 17.0 | 22.2 |
| small-request-10000 | 20.0 | 24.9 | 26.4 | 13.3 (13.2-14.9) | 20.0 | 42.9 |
| small-random | 26.7 | 36.3 | 22.8 | 16.4 (16.2-18.2) | 18.6 (18.3-19.6) | 36.8 |
| small-random-big-heap | 85.7 | 99.9 (97.3-108) | 68.6 (64.5-71.2) | 51.0 | 54.6 (51.2-56.8) | 97.2 (92.6-111) |
| small-align64 | 26.6 | 36.1 | 83.0 | 17.2 (17.2-19.3) | 30.6 | 35.4 |
| small-align-any | 32.1 (31.5-34.0) | 41.1 | 94.8 | 20.5 (19.9-22.4) | 38.9 | 54.8 |
| small-lifetimes | 19.8 (19.6-21.1) | 25.6 (25.2-27.0) | 16.5 (16.3-18.2) | 13.2 | 14.8 | 26.2 |
| moderate-random | 80.3 (76.2-84.3) | 86.4 | 137 | 71.3 (69.6-80.4) | 77.0 | 108 |
| medium-lifo | 81.0 | 86.4 | 27034 | 114 (113-130) | 154 | 197 |
| medium-fifo | 81.1 (80.2-85.9) | 86.0 | 27325 | 113 (112-129) | 153 | 169 |
| medium-random | 210 | 234 (222-239) | 357 | 125 (120-143) | 156 | 275 |
| medium-random-written | 5174 | 5170 | 1525 (1431-1594) | 2458 | 1848 | 2544 |
| mixed-lifo | 50.1 | 58.6 (57.9-65.5) | 4331 | 47.1 (46.4-53.1) | 96.0 | 104 |
| mixed-fifo | 48.0 (46.8-54.2) | 56.8 | 787 | 46.6 (46.2-57.2) | 94.3 | 113 |
| mixed-random | 97.2 | 108 | 135 | 44.3 (43.6-49.8) | 79.9 (78.8-87.5) | 151 (143-161) |
| large-random | 81866 | 81772 | 312004 | 12762 (12617-15950) | 88435 | 1916284 |
| thread-churn | 58.5 (58.3-63.9) | 64.8 | 75.1 | 64.8 (64.3-73.0) | 56.7 | 66.3 |

### 4 threads

| ns | cuw4 | cuw4+checks | glibc | tcmalloc | google-tcmalloc | tbbmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| tiny-random | 18.0 (16.7-19.5) | 23.0 (22.8-26.5) | 15.7 (14.2-16.8) | 11.3 (10.0-11.7) | 14.2 (14.1-15.8) | 25.2 (23.3-27.4) |
| small-random | 29.1 (27.4-31.3) | 37.5 (36.6-42.1) | 24.8 (23.6-26.7) | 19.4 (17.5-19.9) | 21.4 (21.0-23.8) | 40.6 (37.9-43.3) |
| small-lifetimes | 21.4 (20.6-23.9) | 27.5 (26.1-31.3) | 17.3 (16.8-19.7) | 15.1 (14.7-17.3) | 17.2 (16.7-19.3) | 29.0 (26.9-31.8) |
| moderate-random | 90.5 (84.7-96.5) | 92.9 (92.2-104) | 156 (146-168) | 87.7 (81.2-89.4) | 86.3 (84.0-96.2) | 124 (116-133) |
| medium-random | 406 | 431 | 531 (504-559) | 256 (226-259) | 249 (243-275) | 479 |
| mixed-random | 152 (144-156) | 160 | 161 (148-170) | 136 (124-138) | 132 (131-146) | 219 (217-233) |
| small-pipe | 53.2 (53.1-63.1) | 54.5 | 285 | 80.9 (79.8-91.9) | 23.1 | 44.1 (43.7-47.6) |
| mixed-pipe | 45.4 (44.8-49.2) | 48.3 | 1573 (990-1946) | 242 (240-267) | 84.4 | 100 |
| small-fan-out | 46.1 (45.5-52.1) | 52.8 | 550 | 98.2 (97.8-109) | 26.1 | 56.5 |
| small-exchange | 58.9 (58.7-65.0) | 66.4 | 32.1 | 28.5 (28.3-31.3) | 26.9 | 63.3 |
| mixed-exchange | 268 (192-323) | 208 (176-262) | 472 | 49.2 (48.6-54.8) | 99.6 | 179 |
| thread-churn | 77.1 (72.5-83.8) | 78.0 (77.5-89.1) | 167 (159-180) | 107 (96.9-110) | 63.4 (62.6-72.4) | 92.1 (83.6-100) |

### 12 threads

| ns | cuw4 | cuw4+checks | glibc | tcmalloc | google-tcmalloc | tbbmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| tiny-random | 17.9 (17.7-19.9) | 25.0 | 15.4 (14.9-16.1) | 12.0 | 35.2 | 25.0 |
| small-random | 29.4 | 40.5 | 25.4 | 33.1 | 50.4 | 43.1 |
| small-lifetimes | 23.4 | 30.0 | 19.0 | 30.4 (26.6-31.2) | 37.8 | 31.9 |
| moderate-random | 124 | 128 | 172 | 145 | 204 | 183 |
| medium-random | 955 | 956 | 856 | 4481 | 1220 | 1326 |
| mixed-random | 321 | 326 | 195 (185-205) | 1596 | 456 | 504 |
| small-pipe | 59.1 | 60.8 | 302 | 399 | 65.1 (62.5-69.6) | 52.7 |
| mixed-pipe | 49.2 (48.2-52.5) | 53.3 | 1918 (1724-2196) | 1536 | 211 | 375 |
| small-fan-out | 196 (192-206) | 174 | 3986 | 530 | 56.2 | 213 |
| small-exchange | 174 | 198 | 117 | 108 (107-115) | 111 | 192 |
| mixed-exchange | 424 (402-451) | 425 (416-474) | 1187 | 1083 | 323 | 495 |
| thread-churn | 149 | 157 | 399 | 332 | 132 | 208 |

### Where cuw4 wins

- **Order**: `medium-lifo`, `medium-fifo`: an arena becomes empty as a whole and is used again at once.
- **Frees by other threads, mixed sizes**: `mixed-pipe` with 12 threads is 4 times faster than google-tcmalloc and 31 times faster than tcmalloc. A free into an arena of another
  thread is one atomic addition.
- **Many threads** compared to tcmalloc: `medium-random` and `mixed-random` with 12 threads are 5 times faster.
- **Threads that start and exit**: 2.2 - 2.7 times faster than glibc and tcmalloc with 12 threads, 13 % slower than google-tcmalloc.
- **Alignment** compared to glibc: 3 times faster.

### Where cuw4 loses

- **Small objects in one thread**: tcmalloc is 1.4 - 1.7 times faster, google-tcmalloc is equal in `small-lifo` and `small-fifo` and up to 1.6 times faster in the rest. A pair takes 174 instructions
  against 73, see [profile](profile.md#hot-paths-of-pools).
- **`small-exchange`**: 1.5 - 2.2 times slower than glibc and both tcmallocs.
- **`small-fan-out`, `small-pipe` with 4 threads**: google-tcmalloc is 1.8 - 3.5 times faster. Its threads do not touch the memory of the owner, they put it into the cache of their cpu.
- **`medium-random-written`**: 2 - 3.4 times slower than others.
- **`mixed-exchange` with 4 threads, `large-random`**: tcmalloc is 5 - 6 times faster.

Compared one by one, 46 rows, a difference of less than 5 % counts as equal:

| | cuw4 is faster | equal | cuw4 is slower |
| :--- | ---: | ---: | ---: |
| glibc | 29 | 0 | 17 |
| tcmalloc | 17 | 2 | 27 |
| google-tcmalloc | 16 | 7 | 23 |
| tbbmalloc | 42 | 0 | 4 |

## Memory

MiB, less is better. Resident memory is `Rss` of `/proc/self/smaps_rollup` minus its value before the first allocation. The peak is the greatest of about 100 samples. Trim is an
explicit request to give memory back: `cuw4_reclaim` in every thread and `cuw4_cleanup` in a loop, `malloc_trim`, `MallocExtension_MarkThreadIdle` and
`MallocExtension_ReleaseFreeMemory`, `scalable_allocation_command`. Medians of 5 runs, about 64 MiB are live, in `waves` and `shrink` 6 MiB at the end.

- `tiny-replacement`: constant number of objects of 16 - 64 B, random ones are replaced, 20 times each on average
- `small-replacement`: constant number of objects of 16 B - 1 KiB, random ones are replaced, 20 times each on average
- `moderate-replacement`: constant number of objects of 1 - 16 KiB, random ones are replaced, 20 times each on average
- `mixed-replacement`: constant number of objects of 16 B - 256 KiB, random ones are replaced, 20 times each on average
- `waves`: grows with objects of 16 B - 1 KiB, frees random 90 %, grows with objects of 16 - 256 KiB, frees random 90 %, 3 times
- `shrink`: grows with objects of 16 B - 1 KiB, frees random 90 %, replaces random ones of the rest, 20 times each on average
- `lifetimes`: objects of 16 B - 1 KiB, 63 of 64 are freed soon, the others are never freed
- `remote-free`: 4 threads replace objects of 16 B - 1 KiB allocated by each other
- `dead-threads`: 50 generations of 8 threads, objects of 16 B - 1 KiB are freed by threads of later generations

| MiB, peak | cuw4 | glibc | tcmalloc | google-tcmalloc | tbbmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: |
| tiny-replacement | 87.9 | 91.5 | 78.6 | 79.1 | 97.5 |
| small-replacement | 77.5 | 69.4 | 72.1 | 74.3 | 84.4 |
| moderate-replacement | 81.0 | 67.6 | 77.9 | 80.2 | 92.1 |
| mixed-replacement | 263 | 81.9 | 95.2 | 97.0 | 108 |
| waves | 145 | 126 | 130 | 137 | 148 |
| shrink | 76.4 | 68.1 | 70.0 | 72.6 | 72.7 |
| lifetimes | 76.7 | 68.5 | 70.3 | 72.9 | 93.5 |
| remote-free | 80.1 | 71.4 | 77.0 | 75.4 | 83.2 |
| dead-threads | 89.6 | 73.1 | 82.9 | 76.9 | 107 |

| MiB, at the end, after trim | cuw4 | glibc | tcmalloc | google-tcmalloc | tbbmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: |
| tiny-replacement | 87.9 | 91.5 | 78.6 | 79.1 | 97.5 |
| small-replacement | 77.5 | 69.4 | 72.1 | 74.3 | 84.4 |
| moderate-replacement | 81.0 | 66.0 | 77.8 | 79.8 | 92.1 |
| mixed-replacement | 245 | 67.0 | 81.8 | 84.3 | 108 |
| waves | 133 | 17.0 | 43.6 | 40.0 | 126 |
| shrink | 19.9 | 31.8 | 57.3 | 57.0 | 37.6 |
| lifetimes | 76.7 | 68.5 | 70.2 | 72.9 | 93.5 |
| remote-free | 80.1 | 71.4 | 77.0 | 75.3 | 83.2 |
| dead-threads | 89.6 | 73.0 | 82.9 | 76.9 | 106 |

| MiB, everything is freed, after trim | cuw4 | glibc | tcmalloc | google-tcmalloc | tbbmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: |
| tiny-replacement | 0.2 | 0.5 | 29.3 | 13.3 | 2.5 |
| small-replacement | 0.2 | 4.6 | 26.5 | 39.6 | 2.4 |
| moderate-replacement | 0.2 | 0.2 | 14.5 | 26.9 | 2.4 |
| mixed-replacement | 0.3 | 2.7 | 12.6 | 19.5 | 2.4 |
| waves | 0.2 | 1.5 | 29.9 | 17.7 | 2.4 |
| shrink | 0.2 | 4.3 | 16.8 | 18.2 | 2.4 |
| lifetimes | 0.2 | 1.9 | 1.3 | 5.8 | 2.4 |
| remote-free | 0.3 | 14.3 | 56.3 | 39.6 | 2.3 |
| dead-threads | 0.7 | 5.5 | 57.1 | 40.6 | 2.7 |

- One live object above the limit of pools holds its whole chunk of 2 MiB or more. This is `mixed-replacement` and `waves`, the limit was 32 KiB.
- `waves` after a trim is the weak place: few objects are left, and they are in many chunks.
- `lifetimes` was the worst case of arenas, 4.2 GiB for 64 MiB. Pools have solved it, categories are not necessary for it anymore.

## After this run

- The limit of pools is 256 KiB instead of 32 KiB.
- gcc inlines the hot paths of the build with checks again, see [profile](profile.md#checks). The build without checks is not affected.

Measured on 2026-12-28, `123d0db` against the version with both changes, ns, medians of 4 runs of 130 ms over 2 copies of every library. The machine was in use, another program took one
core. So these numbers are rougher than the tables above, compare them only with each other:

| scenario, threads | before | after | before, checks | after, checks |
| :--- | ---: | ---: | ---: | ---: |
| small-pair, 1 | 19.0 | 20.6 | 27.8 | 20.3 |
| small-lifo, 1 | 18.3 | 17.9 | 22.6 | 19.5 |
| small-random, 1 | 26.5 | 26.3 | 34.0 | 27.9 |
| medium-lifo, 1 | 84.6 | 120 | 91.7 | 118 |
| medium-random, 1 | 245 | 134 | 266 | 138 |
| medium-random-written, 1 | 5815 | 1861 | 6239 | 2295 |
| mixed-lifo, 1 | 62.6 | 53.7 | 70.4 | 55.5 |
| mixed-random, 1 | 102 | 59.6 | 128 | 59.6 |
| small-random, 12 | 31.8 | 32.2 | 42.1 | 34.3 |
| moderate-random, 12 | 129 | 129 | 134 | 130 |
| medium-random, 12 | 1037 | 184 | 1069 | 187 |
| mixed-random, 12 | 363 | 217 | 379 | 235 |
| mixed-pipe, 12 | 52.4 | 68.6 | 56.6 | 69.8 |
| mixed-exchange, 4 | 232 | 111 | 222 | 120 |
| mixed-exchange, 12 | 522 | 307 | 528 | 302 |
| thread-churn, 12 | 164 | 163 | 176 | 167 |

Peak of memory in MiB, before and after: `mixed-replacement` 262 and 103, `waves` 145 and 151, the rest is the same.

- Medium and mixed sizes of random lifetimes are 1.7 - 5.6 times faster, `medium-random-written` is not a weak place anymore.
- The price is `medium-lifo`, 1.4 times slower, and `mixed-pipe` with 12 threads, 1.3 times. A program that needs these can set `[pool] max_size_log2 = 15`.
- Checks cost 5 - 9 % for small objects, not 23 - 46 %.

The full run was not repeated with these changes.

## How to choose a config

| the program | config |
| --- | --- |
| most programs | defaults |
| often allocates megabytes, may keep its peak of memory forever | `[rca] retain = on`: `large-random` 4.5 times faster, no difference in most of the others |
| objects of 32 - 256 KiB are freed in the reverse order or by another thread | `[pool] max_size_log2 = 15`: `medium-lifo` 1.4 times faster, `mixed-pipe` 1.3 times, but see the price above |
| has objects above 256 KiB that live long | not a config: `cuw4_alloc_long_term` for them, or `cuw4_alloc_short_term` for the temporary ones |
| has many threads that are mostly idle | call `cuw4_reclaim` in a thread before it falls asleep |
| memory of idle threads matters more than speed | a smaller `[allocator] cache_size_log2` |

Without the cache of chunks, `cache_size_log2 = 0`, `large-random` is 7.6 times slower and `medium-random` with 12 threads 1.3 times, one thread with small, medium or mixed sizes does not notice
it. Before the pools it was 16 - 56 times slower. The numbers of this section are from the version after both changes, measured in the same way.

A thread keeps unused chunks up to `cache_size_log2` (64 MiB) or up to the size of the chunks it has in use, whichever is greater. Chunks of `[rca_huge]` are counted separately.
