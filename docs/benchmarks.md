# Benchmarks

All numbers are from one run of `benchmarks/run.py`, nothing was selected. What was measured separately is marked. In short:

- A single thread works at the speed of glibc and tbbmalloc or faster in most scenarios. tcmalloc is faster than cuw4 on
  small objects, usually by 30 %.
- cuw4 is the fastest one when medium and mixed sizes die in the order of allocation or in the reverse one, and when one
  thread of a pair frees what another one allocates.
- **Small objects that die in random order do not scale**: with 12 threads cuw4 is 7 times slower than glibc.
- **Memory**: if objects die in random order, cuw4 holds 2.5 - 12 times more than is in use, others 1.1 - 2.4 times. If
  a few objects of many live long, it is 66 times, unless they have their own category.

## Environment

- AMD Ryzen 9 5900X, 12 cores, 24 logical cpus, 2 x 32 MiB of L3 cache, 31 GiB of memory
- Linux 7.3.4 (Manjaro), transparent huge pages: `always`
- governor `powersave` (amd-pstate-epp, balance_performance): it was not changed, so frequencies were not fixed
- gcc 16.2.1, `-O3 -DNDEBUG`
- cuw4 `187d224`, cuw3 `b5f1cfa`, glibc 2.44, libtcmalloc_minimal 4.6.10, libtbbmalloc 2.20
- the tables are from `187d224`. A later change gives `[rca_huge]` its own cache of chunks, it concerns only programs that turn
  this section on. A short comparison of `small-random`, `medium-random`, `mixed-random` and `large-random` before and after it
  showed no difference beyond 1 %
- the minimum size and alignment were 16 bytes then, now they are 32
- 2026-12-25, 40 minutes, load average before the start 0.55. This is a desktop: a browser was open
- everything ran in a cgroup with 9 GiB of memory and without swap. In a short check of five scenarios with and without the
  cgroup four differed by less than 2 % and `small-random` by 6 %
- an attempt before this run was ended by the memory limit in `mixed-pipe` with cuw3 and gave no results

## How to reproduce

```
benchmarks/run.py full --cuw3 <sources of cuw3> --extra retain=retain.conf --extra nocache=nocache.conf
```

`retain.conf` and `nocache.conf` are the columns with these names. Everything else has the default config:

```
[rca]
retain = on
```

```
[allocator]
cache_size_log2 = 0
```

To limit the memory, put `systemd-run --user --scope -p MemoryMax=9G -p MemorySwapMax=0 -p OOMPolicy=continue` before the
command. Without `OOMPolicy=continue` the first benchmark that exceeds the limit ends the whole run.

Other columns: `cuw4` is built with `CUW4_ENABLE_CHECKS=OFF`, `cuw4+checks` with `ON`, which is the default of the project.
`cuw4+cat` uses `cuw4_alloc_short_term` and `cuw4_alloc_long_term` where the scenario knows the lifetime.

A cell is the median, the minimum and the maximum follow in brackets if they differ from it by more than 2 %.

## Speed

Nanoseconds that a thread spends to allocate one object, write to it and free it, less is better. If the number does not
grow with the number of threads, the allocator scales perfectly. Every cacheline of small objects is written and every page
(4 KiB) of others if not said otherwise. 10 runs of 500 ms after a warm-up, threads are pinned to cpus.

- `small-pair`: 16 B - 1 KiB, free right after allocation
- `small-lifo`: 16 B - 1 KiB, 1024 objects, last allocated is freed first
- `small-fifo`: 16 B - 1 KiB, 1024 objects, first allocated is freed first
- `small-random`: 16 B - 1 KiB, 10000 objects, a random one is replaced
- `small-random-big-heap`: 16 B - 1 KiB, 200000 objects, a random one is replaced
- `small-align64`: 16 B - 1 KiB aligned to 64 B, 10000 objects, a random one is replaced
- `small-align-any`: 16 B - 1 KiB aligned to 16 B - 4 KiB, 10000 objects, a random one is replaced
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
- `small-exchange`: 16 B - 1 KiB, 1000 objects per thread, any thread replaces any object
- `mixed-exchange`: 16 B - 256 KiB, 1000 objects per thread, any thread replaces any object
- `thread-churn`: 16 B - 1 KiB, threads that replace 512 objects, a half was allocated by the previous thread; includes creation of a thread

### Results: 1 thread

| ns | cuw4 | retain | nocache | cuw4+checks | cuw3 | cuw3+checks | glibc | tcmalloc | tbbmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| small-pair | 17.3 (17.2-18.0) | 17.3 (17.3-19.4) | 17.3 (17.2-19.3) | 19.5 (19.4-21.1) | 36.8 | 43.6 (43.3-46.5) | 12.5 (12.4-12.8) | 12.9 | 22.6 (22.6-23.5) |
| small-lifo | 15.8 (15.7-16.7) | 15.8 | 15.8 (15.7-18.5) | 16.1 | 26.9 (26.6-34.8) | 30.9 | 25.7 | 12.2 (12.0-12.6) | 23.6 (23.0-24.3) |
| small-fifo | 15.8 | 15.8 | 15.8 | 16.1 (16.0-18.7) | 26.6 | 30.6 | 26.2 | 12.2 (12.0-12.8) | 23.7 (23.0-24.4) |
| small-random | 23.0 (22.1-23.6) | 22.9 (22.0-23.5) | 35.8 (35.5-41.7) | 22.7 (22.1-29.1) | 34.2 | 39.5 | 23.8 | 17.7 (17.2-20.2) | 36.1 |
| small-random-big-heap | 63.2 (62.4-64.6) | 63.4 | 77.2 (75.4-77.8) | 65.9 (64.5-67.3) | 96.8 (94.7-100) | 104 (102-109) | 65.1 (62.8-70.1) | 49.4 (47.6-51.0) | 93.1 (89.0-94.7) |
| small-align64 | 24.1 (23.6-25.0) | 24.3 (23.4-25.2) | 37.6 (37.2-43.0) | 23.4 | 34.8 (34.6-37.5) | 39.9 | 81.6 (81.0-84.0) | 17.9 (17.0-18.0) | 34.9 |
| small-align-any | 50.6 (49.0-52.2) | 50.1 (48.9-50.8) | 102 | 51.7 | 121 | 128 | 92.6 | 21.1 (20.1-21.4) | 53.3 |
| medium-lifo | 70.5 (68.8-71.2) | 70.8 (68.9-78.0) | 3924 | 69.4 (67.9-69.9) | 118 (117-121) | 131 (130-134) | 27076 (26816-27856) | 113 | 196 |
| medium-fifo | 70.2 (68.7-71.1) | 70.2 | 3943 | 69.2 (67.3-70.9) | 118 | 130 (129-134) | 27388 (27200-28102) | 113 (112-115) | 167 (163-173) |
| medium-random | 179 | 179 | 4947 | 182 | 1472 | 1483 | 358 (349-365) | 122 | 274 (266-282) |
| medium-random-written | 4765 | 4743 | 10007 | 4775 (4668-4828) | 6930 | 6908 | 1589 (1461-1662) | 2429 (2390-2503) | 2519 (2440-2574) |
| mixed-lifo | 40.3 | 40.6 (40.2-41.9) | 1390 | 40.0 (38.9-40.8) | 1161 | 1170 | 4319 (4292-4450) | 47.2 (46.3-53.5) | 104 (100-107) |
| mixed-fifo | 40.4 (39.5-41.6) | 40.6 (40.0-42.0) | 1389 | 39.7 (39.0-41.9) | 1117 | 1128 | 794 | 46.7 (46.3-47.7) | 113 (110-117) |
| mixed-random | 94.6 | 94.1 (93.1-96.2) | 1493 | 100 | 591 | 605 | 135 | 43.5 | 142 (140-149) |
| large-random | 29685 | 6123 (6076-6248) | 299337 | 29763 | 86122 | 86195 | 95636 | 8966 | 775881 (769999-796700) |
| thread-churn | 72.5 (70.6-73.3) | 57.4 (56.6-59.1) | 72.5 (71.1-74.6) | 72.0 | 71.1 | 74.9 (74.2-76.6) | 74.8 (74.1-76.4) | 64.7 (63.7-66.3) | 66.5 (65.9-68.8) |

### Results: 4 threads

| ns | cuw4 | retain | nocache | cuw4+checks | cuw3 | cuw3+checks | glibc | tcmalloc | tbbmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| small-random | 62.6 (62.0-64.1) | 62.3 (61.8-64.1) | 108 | 64.4 (62.8-65.3) | 67.0 (66.3-69.2) | 67.7 (67.1-70.6) | 24.9 (24.7-28.0) | 19.5 (18.9-22.7) | 37.6 (37.1-42.7) |
| medium-random | 405 | 403 | 17007 | 405 (403-420) | 4701 | 4690 | 522 | 224 | 477 |
| mixed-random | 169 | 169 | 5295 | 173 | 1791 (1764-1845) | 1801 | 148 (143-154) | 122 | 210 |
| small-pipe | 19.8 (17.7-33.7) | 19.7 (16.2-27.6) | 37.7 (37.1-39.2) | 41.3 (40.3-43.1) | 59.4 (58.2-60.1) | 93.9 | 286 | 80.6 (80.2-83.9) | 46.9 (45.9-49.9) |
| mixed-pipe | 42.3 | 42.3 | 1104 (1060-1154) | 39.7 | 6951 | 6965 (6835-7400) | 1791 (1251-1908) | 241 (234-243) | 99.1 |
| small-exchange | 66.2 | 66.1 | 98.4 (98.0-102) | 66.3 | 95.1 | 120 | 32.2 (32.0-33.7) | 28.5 | 62.8 |
| mixed-exchange | 189 | 190 (188-194) | 5193 | 192 (191-198) | 2136 (2002-2288) | 2114 (2037-2203) | 471 | 48.7 (48.2-50.1) | 177 |
| thread-churn | 119 | 65.4 | 119 | 119 | 214 | 224 | 159 | 96.6 | 83.8 |

### Results: 12 threads

| ns | cuw4 | retain | nocache | cuw4+checks | cuw3 | cuw3+checks | glibc | tcmalloc | tbbmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| small-random | 197 (196-203) | 197 | 300 | 197 | 197 | 196 | 26.8 (26.3-27.4) | 34.2 (33.4-34.6) | 42.1 (41.5-43.5) |
| medium-random | 1087 | 1084 | 49980 | 1083 | 11750 | 11807 (11545-11991) | 886 | 4447 | 1339 (1310-1391) |
| mixed-random | 394 | 395 | 14271 (14209-14589) | 395 | 4734 (4614-5009) | 4717 (4592-5097) | 191 (186-193) | 1571 | 492 (475-501) |
| small-pipe | 29.5 (25.0-37.1) | 29.6 (25.6-37.3) | 67.8 (66.0-69.1) | 45.2 (36.4-46.9) | 149 | 149 | 299 | 391 (388-405) | 57.3 (54.5-58.7) |
| mixed-pipe | 45.7 (45.6-52.5) | 45.8 (45.6-48.5) | 1540 (1476-1589) | 43.0 (42.9-46.4) | failed | failed | 1946 (1596-2199) | 1502 (1484-1562) | 372 (364-383) |
| small-exchange | 237 (232-241) | 234 | 265 | 236 (230-241) | 423 (414-431) | 485 (478-505) | 118 (113-121) | 109 (104-110) | 192 (191-197) |
| mixed-exchange | 471 (460-485) | 476 (461-497) | 15023 | 472 (463-484) | 5599 (5153-5854) | 5543 (5353-5707) | 1162 | 1081 (1070-1159) | 499 (474-504) |
| thread-churn | 288 (281-326) | 112 (109-114) | 286 (280-296) | 287 (280-301) | 610 (600-665) | 659 (646-671) | 403 (396-413) | 328 (327-339) | 209 (204-213) |

`failed`: cuw3 exceeded the limit of 9 GiB in all 10 runs, with checks too. Under the same limit cuw4 took about 105 MiB there
(measured separately).

### Where cuw4 wins

- **Order**: `*-lifo` and `*-fifo` with medium and mixed sizes. It is the fastest one there. An arena becomes empty as a
  whole and is used again at once.
- **Pipes**: with 12 threads `small-pipe` is 13 times faster than tcmalloc and 10 times faster than glibc. A remote free is
  one atomic addition in most cases, there are no locks and no transfers between caches. The result of `small-pipe`
  is unstable: 25 - 37 ns. It depends on which of the two threads is faster. If the queue between them is always full it is
  about 45 ns, the build with checks is usually in this state.
- **Large alignments** compared to glibc: 1.8 times faster in `small-align-any`, 3.4 times in `small-align64`.
- **Medium and mixed sizes with 12 threads** compared to tcmalloc: 2.3 - 4 times faster.
- **cuw3**: cuw4 is faster in 29 rows and equal in two, `thread-churn` with one thread and `small-random` with 12. cuw3 did not
  finish the remaining one, `mixed-pipe` with 12 threads.

Checks cost 13 % in `small-pair`, 4 - 6 % in `small-random-big-heap` and `mixed-random` with one thread and 1.5 - 2 times in
`small-pipe`, see above. There is no noticeable loss in the rest.

### Where cuw4 loses

- **`small-random` with many threads.** 23 ns with one thread, 63 with 4, 197 with 12. glibc: 24, 25, 27. Memory inside of an
  arena is not reused until the whole arena is empty, so new objects are always written to memory that has left the caches
  long ago. According to the profile and an estimate of the traffic (about 32 GB/s), all threads together are limited by the
  bandwidth of the memory, not by locks. It is a property of the scheme: smaller chunks did not change it (measured
  separately). `small-exchange` is 2 times slower than glibc and tcmalloc,
  `mixed-random` with 12 threads is 2 times slower than glibc.
- **`medium-random-written`**: 3 times slower than glibc, 2 times slower than tcmalloc. Probably for the same reason: others
  give out memory that is still in the cache.
- **`small-align-any`**: 2.4 times slower than tcmalloc. Probably because of the padding between objects, it takes memory and
  the cache.
- **Small objects in one thread**: tcmalloc is faster by 28 - 35 %, glibc is faster only in `small-pair`, by 38 %.
- **`mixed-random` in one thread, `mixed-exchange` with 4 threads**: tcmalloc is 2.2 and 3.9 times faster.
- **`large-random`**: 3.3 times slower than tcmalloc. Chunks do not fit into the cache of the thread and return to the system.
  With `retain = on` cuw4 is faster than tcmalloc.
- **`thread-churn`**: a new thread begins without memory and requests it from the system. tbbmalloc is 1.4 times faster with 4
  and 12 threads, tcmalloc is 1.2 times faster with 4. `retain = on` makes cuw4 the fastest one.

Compared one by one, 32 rows, a difference of less than 5 % counts as equal:

| | cuw4 is faster | equal | cuw4 is slower |
| :--- | ---: | ---: | ---: |
| glibc | 20 | 3 | 9 |
| tcmalloc | 12 | 0 | 20 |
| tbbmalloc | 23 | 0 | 9 |

## Memory

MiB, less is better. Resident memory is `Rss` of `/proc/self/smaps_rollup` minus its value before the first allocation. The
peak is the greatest of about 100 samples. Live is the sum of requested sizes. Trim is an explicit request to give memory
back: `cuw4_reclaim` in every thread and `cuw4_cleanup` in a loop, the same for cuw3, `malloc_trim`,
`MallocExtension_MarkThreadIdle` and `MallocExtension_ReleaseFreeMemory`, `scalable_allocation_command`. 5 runs, about 64 MiB
are live.

The column to look at is **peak rss / live**.

### small-replacement

constant number of objects of 16 B - 1 KiB, random ones are replaced, 20 times each on average

| MiB | peak live | peak rss | peak rss / live | final live | final rss | after trim | all freed | all freed, after trim |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| cuw4 | 64.1 | 776 | 12.1 | 63.9 | 776 | 738 | 78.2 | 6.2 |
| cuw4+cat | 64.1 | 776 | 12.1 | 63.9 | 776 | 738 | 78.2 | 6.2 |
| retain | 64.1 | 776 | 12.1 | 63.9 | 776 | 776 | 776 | 776 |
| nocache | 64.1 | 806 | 12.6 | 63.9 | 796 | 796 | 12.2 | 6.2 |
| cuw3 | 64.1 | 1026 | 16.0 | 63.9 | 1002 | 1002 | 130 | 130 |
| glibc | 64.1 | 69.4 | 1.1 | 63.9 | 69.4 | 69.4 | 69.4 | 4.6 |
| tcmalloc | 64.1 | 71.8 | 1.1 | 63.9 | 71.8 | 71.8 | 71.8 | 26.2 (25.4-27.6) |
| tbbmalloc | 64.1 | 84.5 | 1.3 | 63.9 | 84.5 | 84.5 | 37.6 | 2.5 |

### mixed-replacement

constant number of objects of 16 B - 256 KiB, random ones are replaced, 20 times each on average

| MiB | peak live | peak rss | peak rss / live | final live | final rss | after trim | all freed | all freed, after trim |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| cuw4 | 70.2 | 328 | 4.7 | 65.2 | 328 | 312 | 76.2 | 6.2 |
| cuw4+cat | 70.2 | 328 | 4.7 | 65.2 | 328 | 312 | 76.2 | 6.2 |
| retain | 70.2 | 328 | 4.7 | 65.2 | 328 | 328 | 328 | 328 |
| nocache | 70.2 | 398 | 5.7 | 65.2 | 366 | 366 | 22.2 | 6.2 |
| cuw3 | 70.2 | 682 | 9.7 | 65.2 | 566 | 566 | 130 | 130 |
| glibc | 70.2 | 81.9 | 1.2 | 65.2 | 81.1 | 67.0 | 61.8 | 2.7 |
| tcmalloc | 70.2 | 94.6 | 1.3 | 65.2 | 94.6 | 81.2 | 81.2 | 12.0 (11.8-12.5) |
| tbbmalloc | 70.2 | 115 | 1.6 | 65.2 | 115 | 108 | 108 | 2.5 |

### waves

grows with objects of 16 B - 1 KiB, frees random 90 %, grows with objects of 16 - 256 KiB, frees random 90 %, 3 times

| MiB | peak live | peak rss | peak rss / live | final live | final rss | after trim | all freed | all freed, after trim |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| cuw4 | 64.1 | 220 | 3.4 | 6.3 | 220 | 176 | 74.2 | 6.2 |
| cuw4+cat | 64.1 | 220 | 3.4 | 6.3 | 220 | 176 | 74.2 | 6.2 |
| retain | 64.1 | 220 | 3.4 | 6.3 | 220 | 222 | 222 | 222 |
| nocache | 64.1 | 226 | 3.5 | 6.3 | 180 | 180 | 14.2 | 6.2 |
| cuw3 | 64.1 | 318 | 5.0 | 6.3 | 318 | 318 | 130 | 130 |
| glibc | 64.1 | 126 | 2.0 | 6.3 | 121 | 17.0 | 11.8 | 1.5 |
| tcmalloc | 64.1 | 129 (128-133) | 2.0 (2.0-2.1) | 6.3 | 129 (128-133) | 43.3 (42.3-46.7) | 43.3 (42.3-46.7) | 29.6 (28.6-33.0) |
| tbbmalloc | 64.1 | 151 | 2.4 | 6.3 | 151 | 127 | 67.3 | 2.5 |

### lifetimes

objects of 16 B - 1 KiB, 63 of 64 are freed soon, the others are never freed

| MiB | peak live | peak rss | peak rss / live | final live | final rss | after trim | all freed | all freed, after trim |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| cuw4 | 63.8 | 4224 | 66.2 | 63.8 | 4224 | 4224 | 126 | 6.2 |
| cuw4+cat | 63.8 | 74.2 | 1.2 | 63.8 | 74.2 | 70.2 | 70.2 | 4.2 |
| retain | 63.8 | 4224 | 66.2 | 63.8 | 4224 | 4224 | 4224 | 4224 |
| nocache | 63.8 | 4224 | 66.2 | 63.8 | 4224 | 4224 | 62.2 | 6.2 |
| cuw3 | 63.8 | 4224 | 66.2 | 63.8 | 4224 | 4224 | 130 | 130 |
| glibc | 63.8 | 68.5 | 1.1 | 63.8 | 68.5 | 68.5 | 68.5 | 1.9 |
| tcmalloc | 63.8 | 70.0 | 1.1 | 63.8 | 70.0 | 70.0 | 70.0 | 1.0 (0.9-2.4) |
| tbbmalloc | 63.8 | 93.6 | 1.5 | 63.8 | 93.6 | 93.6 | 4.7 | 2.5 |

### remote-free

4 threads replace objects of 16 B - 1 KiB allocated by each other

| MiB | peak live | peak rss | peak rss / live | final live | final rss | after trim | all freed | all freed, after trim |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| cuw4 | 64.2 | 536 | 8.4 | 63.5 | 536 | 480 | 480 | 6.3 |
| cuw4+cat | 64.2 | 536 | 8.4 | 63.5 | 536 | 480 | 480 | 6.3 |
| retain | 64.2 | 536 | 8.4 | 63.5 | 536 | 538 | 538 | 538 |
| nocache | 64.2 | 500 | 7.8 | 63.5 | 482 | 480 | 480 | 6.3 |
| cuw3 | 64.2 | 1273 | 19.8 | 63.5 | 1149 | 1149 | 1149 | 509 |
| glibc | 64.2 | 71.5 | 1.1 | 63.5 | 71.5 | 71.4 | 71.4 | 14.2 |
| tcmalloc | 64.2 | 76.7 (76.0-78.7) | 1.2 (1.2-1.2) | 63.5 | 76.7 (76.0-78.7) | 76.7 (76.0-78.7) | 76.7 (76.0-78.7) | 56.4 (55.5-58.2) |
| tbbmalloc | 64.2 | 83.4 | 1.3 | 63.5 | 83.4 | 83.4 | 83.4 | 2.3 |

### dead-threads

50 generations of 8 threads, objects of 16 B - 1 KiB are freed by threads of later generations

| MiB | peak live | peak rss | peak rss / live | final live | final rss | after trim | all freed | all freed, after trim |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| cuw4 | 64.1 | 159 (151-161) | 2.5 (2.3-2.5) | 63.9 | 147 (143-147) | 147 (143-147) | 26.6 (24.6-28.6) | 6.6 (4.6-6.6) |
| cuw4+cat | 64.1 | 157 (151-159) | 2.4 (2.3-2.5) | 63.9 | 147 (141-149) | 147 (141-149) | 24.6 (24.6-28.6) | 4.6 (4.6-6.6) |
| retain | 64.1 | 181 (179-187) | 2.8 (2.8-2.9) | 63.9 | 181 (179-187) | 181 (179-187) | 181 (179-187) | 181 (179-187) |
| nocache | 64.1 | 159 (153-165) | 2.5 (2.4-2.6) | 63.9 | 153 (139-157) | 153 (139-157) | 8.6 (8.6-10.7) | 4.6 (4.6-6.7) |
| cuw3 | 64.1 | 831 (822-882) | 13.0 (12.8-13.8) | 63.9 | 621 (534-726) | 621 (534-726) | 325 (38.9-535) | 26.9 (12.9-54.9) |
| glibc | 64.1 | 73.1 | 1.1 | 63.9 | 73.1 | 72.9 | 51.7 (31.8-65.3) | 5.5 (5.4-5.7) |
| tcmalloc | 64.1 | 82.6 | 1.3 | 63.9 | 82.6 | 82.6 | 82.6 | 56.8 (55.5-58.9) |
| tbbmalloc | 64.1 | 107 | 1.7 | 63.9 | 107 | 107 | 107 | 2.7 (2.7-2.8) |

### What it means

- One live object holds its whole chunk, 2 MiB or more. This is why random lifetimes are expensive: 12.1 times for small
  objects, 8.4 if other threads free them, 4.7 for mixed sizes, 3.4 for `waves`, 2.5 for `dead-threads`. glibc, tcmalloc and
  tbbmalloc need 1.1 - 2.4 times.
- `lifetimes` is the worst case: one object of 64 lives long, and it is in almost every chunk. 4.2 GiB are held for 64 MiB.
  Categories solve it completely: 74 MiB. **They help only if the program knows which objects live long.** In the other
  scenarios it does not, and `cuw4+cat` is equal to `cuw4`.
- After everything is freed a thread keeps up to 64 MiB of chunks and the arenas it allocates from. In `remote-free` 480 MiB
  remain: the threads are idle and do not take back what others have freed. A trim returns almost everything.
- With `retain = on` memory never returns to the system, even after a trim.
- cuw4 needs less memory than cuw3 everywhere except for `lifetimes` without categories, where they are equal.

## Order of chunks

`[allocator] chunk_order`, measured separately on 2026-12-26 with 32 bytes as the minimum size. **It changes almost nothing**: memory of an
arena is not reused piece by piece, so the order decides only who gets the rest of an arena that could not serve some request. In
`small-replacement` such rests served 23 KiB of 1.3 GiB, in `mixed-replacement` 23 MiB of 1.3 GiB.

| MiB, peak / after trim | none | small_first | big_first |
| :--- | ---: | ---: | ---: |
| small-replacement | 824 / 780 | 824 / 780 | 824 / 780 |
| moderate-replacement | 536 / 450 | 536 / 450 | 536 / 450 |
| mixed-replacement | 328 / 318 | 328 / 306 | 336 / 308 |
| mixed-replacement, 256 MiB are live | 1640 / 1562 | 1640 / 1578 | 1640 / 1540 |
| waves | 224 / 182 | 224 / 182 | 224 / 182 |
| lifetimes, 16 MiB are live | 1092 / 1092 | 1092 / 1092 | 1092 / 1092 |

Speed differs by at most 1 % in `small-random`, `medium-random`, `medium-random-written`, `mixed-random` and `mixed-exchange`. The exception is
`large-random`, where the kernel takes most of the time: `small_first` is 11 % faster with one thread, 12 % with two and 1 % with four, but 7 %
slower with `cache_size_log2 = 27`.

## How to choose a config

| the program | config |
| --- | --- |
| most programs | defaults |
| often allocates megabytes, often starts threads, may keep its peak of memory forever | `[rca] retain = on`: `large-random` 5 times faster, `thread-churn` with 12 threads 2.6 times faster, no difference in most of the others |
| has some objects that live long | not a config: `cuw4_alloc_long_term` for them, or `cuw4_alloc_short_term` for the temporary ones |
| has many threads that are mostly idle | call `cuw4_reclaim` in a thread before it falls asleep |
| memory of idle threads matters more than speed | a smaller `[allocator] cache_size_log2` |

Do not turn the cache off without a reason. The column `nocache` shows the price: most scenarios with medium and mixed
sizes become 16 - 56 times slower, because every chunk goes through the system. The peak of memory hardly changes: 12.6 times
instead of 12.1 in `small-replacement`, 5.7 instead of 4.7 in `mixed-replacement`, 7.8 instead of 8.4 in `remote-free`. Less
memory remains only after most of it is freed.

A thread keeps unused chunks up to `cache_size_log2` (64 MiB) or up to the size of the chunks it has in use, whichever is
greater. So the memory it holds can be two times more than its arenas need. Chunks of `[rca_huge]` are counted separately.

cuw4 is a poor choice for a program with many threads and small objects of random lifetimes, or if memory is scarce and
lifetimes are not known.
