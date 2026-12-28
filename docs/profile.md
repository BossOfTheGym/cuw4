# Profile

Where the time of the [benchmarks](benchmarks.md) goes, measured with `perf` on 2026-12-26, before the pools of
`plan/DESIGN_POOLS.md`, so all allocations here are in arenas. In short:

- **Small and moderate objects that die in random order are limited by the memory of the machine, not by the allocator.**
  Confirmed. The code of cuw4 takes 6 - 10 ns per object with any number of threads, the rest is the program waiting for lines
  that have left the L3 cache.
- **`small-exchange` and `small-fan-out` are limited by something else**: threads compete for the retire word in the handle of a
  chunk.
- Pools up to 4 KiB should solve the first problem for `small-random` and `tiny-random`, but not for `moderate-random`: 80 % of
  its bytes are in bigger objects.

## Environment

- Ryzen 9 5900X: 12 cores, 2 x 32 MiB of L3, cores 0 - 5 and 6 - 11. Linux 7.3.4, `perf` 7.3.4, governor and huge pages as in
  `benchmarks.md`
- cuw4 `f2916b6`, `-O3 -DNDEBUG -g`, `CUW4_ENABLE_CHECKS=OFF`, default config, glibc 2.44, tcmalloc from gperftools 2.19.3
- a desktop with a browser open, load average 1.9 before the first measurement, later 2 - 23, mostly the
  benchmark itself
- threads are pinned, thread `i` to core `i`: 4 threads share one L3. Medians of 3 - 5 runs, only the measured phase

"Lines from memory" are fills of L1 from memory plus prefetches of L2 from memory, 64 bytes each. Lines written back are not
counted: the counters of the memory controller need a kernel module that is not loaded. In these scenarios almost every line is
written, so the bus carries about twice as much.

## What the machine can do

A loop that writes one byte per cacheline of its own 64 MiB, the same way the benchmark does:

| threads | GB/s, all threads | ns per line for a thread |
| ---: | ---: | ---: |
| 1 | 21 | 3.0 |
| 4 | 18 | 14.4 |
| 12 | 17 | 45.4 |

Only reading gives 36 GB/s with 12 threads, writing past the caches 36. **One thread is enough to use the whole bandwidth for
writing.** If the buffers fit into L3 a thread writes 100 GB/s and more.

## Limited by the memory

| scenario | threads | allocator | ns | lines from memory per object | GB/s | lines x 45.4 ns |
| :--- | ---: | :--- | ---: | ---: | ---: | ---: |
| small-random | 1 | cuw4 | 23.6 | 0.74 | 2.0 | |
| | 4 | cuw4 | 67 | 5.6 | 21 | |
| | 12 | cuw4 | 205 | 4.6 | 17 | 211 |
| | 12 | glibc | 25 | 0.12 | 3.6 | |
| tiny-random | 12 | cuw4 | 38 | 0.98 | 20 | 45 |
| moderate-random | 1 | cuw4 | 70 | 0.27 | 0.3 | |
| | 4 | cuw4 | 994 | 70 | 18 | |
| | 12 | cuw4 | 3372 | 73 | 18 | 3320 |
| | 12 | glibc | 171 | 0.5 | 2.3 | |
| medium-random-written | 1 | cuw4 | 4813 | 1056 | 14 | |
| | 1 | glibc | 1628 | 73 | 2.9 | |
| | 12 | cuw4 | 65000 | 1362 | 15 | 61800 |
| | 12 | glibc | 53500 | 1151 | 17 | 52300 |
| small-lifetimes | 12 | cuw4 | 201 | 5.6 | 22 | 255 |
| | 12 | cuw4+cat | 41 | 1.2 | 23 | |
| | 12 | glibc | 18 | 0.17 | 7.3 | |
| mixed-random | 12 | cuw4 | 417 | 11 | 20 | 499 |
| small-align-any | 12 | cuw4 | 273 | 11 | 30 | 492 |

Measured:

- cuw4 with 12 threads moves as much as the plain loop can. The time follows from the number of lines alone (last column),
  within 30 %. The exception is `small-align-any`: it moves 30 GB/s, probably many lines there are only read, by prefetches of
  the padding.
- glibc stays in L3 in `small-random`, `tiny-random` and `moderate-random`.
- A thread walks over 32 MiB in `small-random` and 26 MiB in `moderate-random` (addresses sampled for one second), the live
  objects take 2.5 MiB. The estimate before the measurement was 23 MB. A lower bound with 12 threads is 25 MiB per thread.
- It is the capacity of L3 that matters. Two threads on one L3 against two threads on different ones: `small-random` 37 and 24.5
  ns, `moderate-random` 223 and 74. Four threads on one L3 against 2 + 2: 68 and 53, 1074 and 209.
- `small-lifo` and `small-pair` with 12 threads take 18.4 and 19.5 ns, with one 17.0 and 18.0: the code itself scales.

Who the time belongs to, % of cycles. "Program" is the benchmark, it reads and writes the objects:

| scenario | threads | cuw4 | program | kernel |
| :--- | ---: | ---: | ---: | ---: |
| small-lifo | 1 | 56 | 44 | 0 |
| small-random | 1 / 4 / 12 | 24 / 13 / 4 | 74 / 82 / 95 | 2 / 4 / 0 |
| tiny-random | 12 | 19 | 79 | 1 |
| moderate-random | 1 / 12 | 11 / 2 | 88 / 93 | 1 / 5 |
| medium-random-written | 1 | 0 | 95 | 5 |
| mixed-random | 1 / 12 | 33 / 29 | 65 / 69 | 2 / 2 |
| small-align-any | 1 / 12 | 12 / 9 | 86 / 91 | 2 / 0 |
| small-exchange | 4 / 12 | **65 / 61** | 35 / 36 | 0 / 2 |
| small-pipe | 4 / 12 | 31 / 31 | 69 / 67 | 0 / 1 |
| small-fan-out | 4 / 12 | **77 / 83** | 22 / 13 | 1 / 1 |
| large-random | 1 / 12 | 0 / 0 | 28 / 55 | **72 / 44** |
| thread-churn | 1 / 4 / 12 | 10 / 10 / 10 | 15 / 17 / 15 | **72 / 68 / 69** |

In `small-random` with 12 threads 65 % of all samples are at one place of the program: it has just read the first word of the
object it is going to free. The read belongs to the program, but the line is not in the cache because of where the allocator
puts objects.

## Problems

1. **Memory is reused too late**, all the scenarios of the table in the previous section. With 12 threads the
   program takes 70 - 95 % of the time, most of it is waiting for the memory.
2. **The retire word**, scenarios where other threads free.
   - `small-fan-out`: 75 % of cycles with 12 threads and 63 % with 4 are spent on one cacheline, the shared one of the handle:
     the compare-and-swap of the retire word and the read of the owner next to it. 96 % of the latency of sampled loads is on
     the lines of 4 handles.
   - `small-exchange`: 50 % of cycles with 12 threads, 42 % with 4. Only 7 GB/s come from memory, so this is **not** the
     bandwidth.
   - `small-pipe`: 13 %, there is only one thread that frees.
   - It is a loop with compare-and-swap, so under contention an attempt may fail and be repeated.
3. **The kernel clears pages**: 64 % of `large-random` with one thread, 14 % of `thread-churn`. In the former the chunks do not
   fit into the 64 MiB cache of the thread, in the latter a new thread has none.
   Chunks cost more than the clearing: with `retain` the kernel takes 320 cycles per object of `thread-churn` instead of 650 with
   12 threads, 189 instead of 259 with one. What remains is the creation of threads, all allocators pay for it.
4. **Length of the code**: 264 instructions per object in `small-random`, glibc has 152, tcmalloc 141, the loop of the benchmark
   is included and the same for all. There is no single hot spot. This is why tcmalloc is faster in one thread, where the memory
   is not the limit.
5. Not explained: in `mixed-random` cuw4 takes 35 ns with one thread and 120 with 12, more than the code needs. The store queue
   is full for 30 - 40 % of cycles, so probably stores of the allocator wait for the ones of the program. Not proven.

## Why results differ between runs

`moderate-random` is at the edge of L3: 26 MiB of 32. Anything else that uses the same L3 pushes it over. A program that writes
to 24 MiB in a loop on another core:

| ns | alone | on the same L3 | on the other L3 |
| :--- | ---: | ---: | ---: |
| moderate-random, 1 thread | 75 | **434** | 76 |
| moderate-random, 2 threads | 371 | 841 | 361 |
| moderate-random, 4 threads | 1118 | 1591 | 1106 |
| small-random, 1 thread | 24 | 38 | 25 |
| tiny-random, 2 threads | 17.4 | 21.2 | 16.9 |
| glibc in the same scenarios | | at most 8 % slower | |

Even without it two threads gave 212 - 406 ns in different runs. In 15 short runs on an idle machine: `moderate-random` 70 - 97
ns with one thread, 989 - 1147 with 4 (in other runs with 12: 2724 - 3923),
`tiny-random` 15.4 - 17.0 and 18.4 - 21.9. A difference of 2 times in `tiny-random` was
not reproduced, the same reason is likely but not proven. For final numbers: nothing else on the machine, and the list of cpus
in the description, because 4 threads on one L3 and on two are different experiments.

## Minimum size of 32 bytes

`ca9c858` against `f2916b6`, 6 alternating runs, median ns:

| | small-pair | small-lifo | small-random | tiny-random |
| :--- | ---: | ---: | ---: | ---: |
| 1 thread | 17.7 / 18.0 | 17.2 / 17.0 | 27.3 / 25.6 | 16.2 / 16.1 |
| 12 threads | 19.6 / 19.5 | 18.7 / 18.4 | 206 / 216 | **32.1 / 39.1** |

The code is not slower. `tiny-random` with 12 threads is 22 % slower, `small-random` 5 %: objects take more space, 0.99 lines
from memory instead of 0.81 per object of `tiny-random` at the same 20 - 21 GB/s.

## What pools will solve

These are conclusions, nothing of it is measured.

- `small-random`, `tiny-random`, `small-lifetimes` without categories: yes. About 3 MiB per thread are in use, 6 threads fit
  into one L3. The number to look at is lines from memory per object, it should drop from 4.6 to the level of glibc, 0.1.
- `small-align-any`: yes for the traffic. But an object of 16 bytes aligned to 4 KiB takes a chunk of 4 KiB.
- `moderate-random`: **no** with `max_size_log2 = 12`. Objects above 4 KiB have 80 % of the bytes and stay on arenas. Try 14.
- `mixed-random`, `medium-random-written`: no, about 90 % of the touched pages of the former are in objects above 4 KiB, the
  latter has only such.
- `small-fan-out`: partly. Neighbouring objects of different sizes go to different segments, so there are about 10 words instead
  of one. With one size only it is one word per 256 KiB: 103 -> 59 ns with 4 threads, no difference with 12.
- **Direct retire keeps one word per chunk of the rca, the same as now**, and pushing to a list needs a compare-and-swap. Expect
  it to lose in `small-fan-out`.
- `small-exchange`: little. The word was last written by another thread in most cases, however many words there are. One word per
  256 KiB (chunks of this size, see below) gave 18 % with 12 threads.
- `large-random`, `thread-churn`, one thread against tcmalloc: no.

## Ideas for the rest

All of them were tried except for the common stock of chunks, the numbers are ns before and after. The changes of
the code are not in the repository and passed no tests, only the benchmarks.

- **`fetch_add` instead of the loop in `retire_data`.** An amount is never zero, so a word that is not zero can mean "retired"
  and no flag is needed. `small-fan-out` 106 -> 56 with 4 threads, 388 -> 199 with 12, `small-pipe` with 12 37 -> 20,
  `small-exchange` with 12 224 -> 206 (one round of two, the other one was disturbed). No difference in one thread. Good for
  arenas only, a list of chunks cannot do this.
  **Done**, then the word was moved away from the owner to its own cacheline: `small-fan-out` 107 -> 58 -> 40 with 4 threads on one
  L3, 362 -> 196 -> 129 with 12, `small-exchange` with 12 231 -> 218 -> 168. The numbers in the tables above are from before.
- **Smaller chunks**, `min_chunk_size_log2 = 18`, `max_chunk_size_log2 = 25`: `moderate-random` 1097 -> 311 with 4 threads, 3757
  -> 707 with 12, `small-pipe` 35 -> 21 with 12, `small-exchange` 225 -> 184. A thread walks over 15 MiB instead of 26. No gain
  in `small-random` with many threads, `mixed-random` and `medium-random-written`. The price is 10 - 13 % with one thread, there
  are more misses of the tlb. Memory was not measured. With chunks of 16 KiB `small-fan-out` takes 136 instead of 383: more
  words, less competition.
- **A bigger cache of chunks**, `cache_size_log2 = 28`: `large-random` 34 -> 7.6 us with one thread, 211 -> 47 with 12, as good
  as `retain`. It does nothing for `thread-churn`, `retain` does: 410 -> 123 with 12. A small common stock of committed chunks
  for new threads might be enough.
- A prefetch for writing before the owner is read gave nothing.

## Hot paths of pools

`123d0db`, 2026-12-28, gcc 16.2, no checks, counted in the disassembly of `cuw4_alloc` and `cuw4_free`. Instructions of a pair when nothing special happens:

| part | alloc | free |
| :--- | ---: | ---: |
| tla of the thread, the allocator | 8 | 8 |
| request -> size of a pool, limits, alignment | 21 | 15 |
| pointer -> chunk -> owner, type -> segment | - | 33 |
| list of segments, list of free pieces | 19 | 10 |
| verification of the free: address, size, count | - | 18 |
| statistics | 8 | 8 |
| is the allocation shadow on | 3 | 3 |
| `busy`, countdown to maintenance | 4 | 4 |
| stack frame, saved registers, return | 4 | 8 |
| **total** | **67** | **107** |

`small-lifo` takes 236 instructions per object, 62 are the benchmark. tcmalloc (gperftools) takes 135, so 73 for the same pair.

What the parts cost, one switched off at a time, one thread, ns. The machine was not idle, so these are minima of 8 runs:

| | now | no statistics | no verification | no `busy` | none of them | tcmalloc |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| small-lifo | 17.7 | 17.4 | 16.8 | 18.0 | 16.4 | 11.9 |
| small-random | 24.9 | 24.2 | 23.7 | 25.2 | 22.7 | 16.1 |
| small-pair | 18.7 | 18.2 | 18.0 | 18.9 | 17.5 | 12.5 |

- **Statistics are cheap**: 2 - 3 %. Each operation loads the size from `PoolSize::sizes_` and updates two counters, a load, an addition and a store each: the
  accesses are atomic, and gcc does not join them into one instruction. The counters are on one cacheline that is always in L1.
- One counter per size instead of the two, with bytes computed by whoever reads the statistics, needs 3 instructions instead of 8 and no table in the hot path.
  It wins 0 - 2 %, a half of what the statistics cost. Not taken so far.
- **Everything that can be switched off is a fifth to a quarter of the distance to tcmalloc.** The rest is the way itself. A free goes from the pointer to
  the handle of the chunk, then to the handle of the segment, checks it and changes it; both the allocation and the free compute the size of the pool.
  A cache of pieces per size in front of the segments was tried in stage 14 and lost, see "pool allocator" in `plan/DESIGN.md`: every free still has to find
  the segment to verify the address and the size.

### Checks

`CUW4_ENABLE_CHECKS` costs about 50 instructions per pair. Since `113d485` it was 110: the file had grown, gcc reached its limit for the growth by inlining and made
calls of `PoolSize::at_least`, `begin_use` and `end_use`. `--param=inline-unit-growth` in `cuw4/CMakeLists.txt` raises the limit; 80, 150 and 400 give the same
library, the default is 40. Without checks the library is not affected, and clang has no such limit. **Compare builds with checks too**, instructions per object show it at once.

## How to repeat

Build with `-DCUW4_BUILD_BENCHMARKS=ON -DCUW4_ENABLE_CHECKS=OFF -DCMAKE_CXX_FLAGS=-g`. The benchmark runs as the user and only
`perf` as root. The warm-up takes a half of the given time and does the same work, so it is enough to skip it.

```bash
bench() { # allocator library scenario threads
    systemd-run --user --scope -q -p MemoryMax=9G -p MemorySwapMax=0 -p OOMPolicy=continue \
        build/benchmarks/bench_speed "$@" 4000 0,1,2,3,4,5,6,7,8,9,10,11 &
    sleep 3.5
}
counters() { sudo perf stat -p "$(pgrep -n bench_speed)" -e "$1" -- sleep 1; wait; }
record() { sudo perf record -p "$(pgrep -n bench_speed)" -o build/perf.data "${@:2}" -e "$1" -- sleep 1; wait; sudo chown "$USER" build/perf.data; }

bench cuw4 build/cuw4/libcuw4.so small-random 12
counters ls_any_fills_from_sys.mem_io_local,l2_pf_miss_l2_l3,cycles:u,cycles:k
```

- Value per object = counter / (10^9 x threads / ns), where ns is the result of the benchmark. Halve the number of threads for
  `small-pipe`. It does not work for `small-fan-out`.
- Not more than 5 hardware events at once. Others: `ls_any_fills_from_sys.{lcl_l2,int_cache,ext_cache_local}`, `l1_dtlb_misses`,
  `l2_dtlb_misses`, `instructions:u`, `page-faults`, `de_dis_dispatch_token_stalls1.store_queue_rsrc_stall`.
- `thread-churn`: `-a -C 0-11` instead of `-p`.
- Shares, they differ by a few % between runs: `record cycles -F 3000`, then `perf report -i build/perf.data --sort dso` or
  `--sort srcline`. The kernel has names only with `sudo perf report -f`.
- Competition for lines: `perf c2c` reports no HITM on this cpu. Instead `record ibs_op// -d -W -F 9000` and `perf script -i
  build/perf.data -F tid,addr,weight,ip,srcline`, grouped by `addr / 64`. Lines used by several threads with a great sum of
  `weight` are the ones.
- Another allocator: `glibc -`, `tcmalloc /usr/lib/libtcmalloc_minimal.so.4`, `cuw4-categories build/cuw4/libcuw4.so`. Another
  config: `CUW4_CONFIG=<file>`.
