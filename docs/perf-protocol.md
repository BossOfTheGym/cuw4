# How the profiles are taken

The order of steps, the commands, what to look at and what follows from it. The results themselves are in [profile.md](profile.md). `scripts/perf.py`
does every step below and prints the commands of `perf` that it runs, so they can be repeated by hand.

## Preparation

```bash
cmake -S . -B build-perf -DCMAKE_BUILD_TYPE=Release -DCUW4_BUILD_BENCHMARKS=ON -DCUW4_BUILD_TESTS=OFF \
      -DCUW4_ENABLE_CHECKS=OFF -DCMAKE_CXX_FLAGS=-g
cmake --build build-perf -j6
build-perf/benchmarks/bench_speed list      # scenarios
```

- `-g` changes no code, without it there are no lines of the source.
- Nothing else runs on the machine. Another program on the same L3 changes some scenarios 5 times.
- Threads are pinned. Cpus 0 - 5 and 6 - 11 of this machine have different L3: two threads on 0,1 and on 0,6 are two different experiments.
- The benchmark warms up for a half of its time, `perf` is attached only after that.
- The benchmark runs as the user. Only `perf` needs `sudo`, and only for the kernel, for the whole system and for `ibs_op`.

## Step 1. Where does the time go at all

```bash
scripts/perf.py -b build-perf hot small-random 12
#   systemd-run ... bench_speed cuw4 build-perf/cuw4/libcuw4.so small-random 12 4000 0,1,...,11 &
#   perf record -e cycles:u -F 3000 -p <pid> -o build-perf/perf.data -- sleep 1.5
#   perf report -i build-perf/perf.data --stdio --sort dso,symbol
```

```
94.97%  bench_speed       run_round(Worker&)
 1.71%  libcuw4.so.0.1.0  allocate(cuw4::ArenaCategory, unsigned long, unsigned long)
 1.65%  libcuw4.so.0.1.0  deallocate(cuw4::ThreadLocalAllocator*, ...)
```

Look at the share of the library against the share of the program (`run_round` is the benchmark, it writes to the objects).

- **The time is in the program**: the allocator is fast, but gives out memory that is not in the cache. Step 2.
- **The time is in the library, one thread**: the code is long or waits for something. Step 4.
- **The time is in the library, many threads, and it grows with their number**: they compete for a cacheline. Step 3.
- **The kernel** (`--kernel`): clearing of pages, creation of threads. Then look at how often chunks are committed.

## Step 2. Does it wait for the memory

```bash
scripts/perf.py -b build-perf counters small-random 12
#   perf stat -e instructions:u,cycles:u,branch-misses:u -p <pid> -- sleep 0.5
#   perf stat -e ls_any_fills_from_sys.{lcl_l2,int_cache,ext_cache_local,mem_io_local}:u ...
#   perf stat -e l2_pf_miss_l2_hit_l3:u,l2_pf_miss_l2_l3:u,l1_dtlb_misses:u,l2_dtlb_misses:u ...
```

The script divides by the number of objects: counter per second * ns / threads / 10^9.

| counter | meaning | what is suspicious |
| --- | --- | --- |
| `instructions:u` | length of the code, the loop of the benchmark included | much more than glibc, 152 in `small-random` |
| `cycles:u` | time | few instructions and many cycles: it waits |
| `branch-misses:u` | mispredicted branches, about 15 - 20 cycles each | more than 1 - 2 |
| `..lcl_l2` | lines that L1 got from L2 | normal |
| `..int_cache` | from L3 or from another core on the same L3 | many if threads exchange objects |
| `..ext_cache_local` | from the other L3 | any, it is the most expensive way |
| `..mem_io_local` | from memory | close to zero if memory is reused well |
| `l2_pf_miss_l2_l3` | the same, but a prefetch asked for it | add it to the previous one |
| `l1_dtlb_misses`, `l2_dtlb_misses` | misses of the tlb | small pages, or memory all over the place |

**Lines from memory per object** is the main number, the script prints the sum. In `small-random` with 12 threads it was 4.6 with arenas, 0.1 with pools and in glibc.

Then compare the traffic with what the machine can do: a loop that only writes to memory reaches 17 GB/s here with 12 threads. If the scenario has about the same, the memory is the limit, and
a faster code would change nothing. Check: lines per object * 45 ns, the time of one line for a thread, must give about the time of the object.

```bash
scripts/perf.py -b build-perf touched small-random 1
#   sudo perf record -e ibs_op// -F 9000 -d -W -p <pid> ...
#   perf script -F tid,addr,weight,ip      distinct blocks of 256 KiB for every thread
```

It answers why the lines are not in the cache: over how much memory a thread walks. 32 MiB with arenas while the live objects take 2.5: a whole L3 for each thread. The memory of
the benchmark itself is included, a few MiB, so compare with glibc.

## Step 3. What do threads fight for

```bash
scripts/perf.py -b build-perf lines small-fan-out 4
#   sudo perf record -e ibs_op// -F 9000 -d -W -p <pid> -o build-perf/perf.data -- sleep 1.5
#   perf script -i build-perf/perf.data -F tid,addr,weight,ip,srcline
```

`ibs_op` samples instructions and tells the address and the latency of loads. The script groups them by cacheline. `perf c2c` is made for this, but it reports no conflicts on this cpu.

```
95.8% of the latency is on lines that several threads use
  7f6d48004980   49.5%   4 threads   128 samples  atomic_base.h:1056 +8 35.1%, atomic_base.h:1156 +8 3.8%
  7f6d48004a00   43.0%   4 threads   135 samples  atomic_base.h:1056 +8 30.1%, fast_arena.impl.hpp:121 +32 3.3%
```

- One or a few lines with all the threads and most of the latency: that is the place. `+8` is the offset in the line, so the field can be found in the structure. Here it is the retire
  word in the handle of a chunk, 64 bytes per handle.
- Different offsets of one line used by different threads: false sharing, the fields should be on different lines.
- Many lines with a little latency each: the objects themselves travel between the cores, this is the scenario and not the allocator.

If one thread allocates and others free, look at them separately. The slowest side decides, and a "slow" function may just be waiting for the others:

```bash
scripts/perf.py -b build-perf threads small-pipe 2
#   perf record -e cycles:u -F 5000 ... ; perf script -F tid,ip,sym
```

This is how it was found that `small-pipe` became slower after the pools were made faster: the thread that allocates spent its time in the queue of the benchmark, which was always full.

## Step 4. Which instructions

```bash
scripts/perf.py -b build-perf code small-lifo 1 --dso libcuw4.so.0.1.0       # perf report --sort srcline
scripts/perf.py -b build-perf asm small-lifo 1 --symbol cuw4_free            # perf annotate --stdio -s cuw4_free
```

- The samples of a slow instruction are usually shown at the **next** one or a bit later. A hot `test` or `je` after a load means that the load is slow, a hot instruction after `lock cmpxchg` means that
  the exchange is.
- A few hot instructions: something waits for a cache or for another core. Evenly spread: the code is just long, then only fewer instructions help.
- Things that were found this way: saving of registers for a path that is almost never taken, the stack protector in every free, a walk over a list that is in the cache of another core.

## Before a conclusion

- Change only one thing, compare with `scripts/compare/cmp.py` (branches with pools): alternating runs, several copies of every library. One file of a library can be 5 % slower than its own copy.
- Repeat. Shares differ by a few % between runs, the time by 2 - 5 %.
- A hypothesis is confirmed when a change that removes the cause removes the loss. Shares alone only suggest it. For example, one `fetch_add` instead of the loop with compare-and-swap made
  `small-fan-out` twice as fast, so the loop was the cause.

## Traps of this machine

- Not more than 5 hardware events at once, otherwise `perf` measures them by turns and the numbers are estimates.
- Lines written back to memory are not counted: the driver of the memory controller is not loaded. The real traffic is up to twice as high.
- `small-fan-out` sums the time of both sides, `small-pipe` has only a half of the threads that allocate. The script takes the second into account, for the first use only ratios.
- `thread-churn`: its threads live too short to attach to them, so the whole cpus are measured (`-a -C`), together with everything else that runs there.
- Names of functions of the kernel are visible only with `sudo perf report -f`.
