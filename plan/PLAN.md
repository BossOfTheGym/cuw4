# cuw4: plan

Every stage is done by a separate agent. Stages with the same number run in parallel, at most 4 agents at once.
The coordinator starts agents, reviews reports, merges branches into `master` and starts the next number.

## Coordinator

The coordinator is the session the owner talks to. It keeps its context small and does not write the code itself.

- Start: read `plan/`, check `git log`, `git worktree list` and the status table at the end of this file, continue from the first
  unfinished stage. The owner approved running every stage by a separate agent, at most 4 at once.
- Prompt for an agent: the stage name, the path of this repository, "follow `plan/PLAN.md`". Everything else is in the files.
- After a stage: read the report, check the diff and run the tests yourself, merge into `master`, remove the worktree, update the
  status table. Send problems back to the same agent.
- Deviations from `DESIGN.md` are fixed in `DESIGN.md`. Changes of `TASK.md` need the approval of the owner.
- The repository is local, there is no remote. Talk to the owner in Russian, everything in the repository is in English.
- Commits have no attribution lines, whatever the tool adds by default: `git log --format=%B | grep -ci co-authored` must give 0.
- Tests by yourself, 3 - 4 minutes for all configs: in the worktree set `BUILD_ROOT=$PWD/build-coordinator JOBS=5 TEST_JOBS=3`, put googletest there once
  (copy it from the build directory of the agent or `git clone --depth 1 --branch v1.17.0 https://github.com/google/googletest.git $BUILD_ROOT/googletest-v1.17.0`; configs that start together would
  clone it at the same time and fail), then run three chains in parallel: `tsan, clang`, `asan, nochecks`, `debug, static, release, custom`, each chain in its own
  cgroup.
- Agents that work at the same time and both measure share a lock: `flock -s /home/pingas/Desktop/cuw4-worktrees/.machine.lock` around builds and tests, `flock -x`
  around benchmarks, no command holds it for more than about 5 minutes.
- Benchmarks run alone on the machine, in a cgroup with `-p OOMPolicy=continue`, otherwise one failed scenario ends the whole run. Tell the owner
  before a long run.
- The machine has 31 GB of memory and no swap. It ran out of memory twice while tests were running, a program of the owner was killed.

## Rules for every agent

1. Read `plan/TASK.md`, `plan/DESIGN.md`, `plan/DESIGN_POOLS.md` (stages from 10 on) and your stage here. Read the cuw3 files listed in your stage. cuw3 is read-only.
2. Work in your own worktree and branch, never in the main checkout:
   `git -C /home/pingas/Desktop/cuw4 worktree add /home/pingas/Desktop/cuw4-worktrees/<stage> -b stage/<stage> master`
3. Stay inside the files of your stage. If you need a change elsewhere, make the minimal one and report it.
4. Definition of done:
   - builds without warnings (`-Wall -Wextra`) with gcc and clang;
   - tests of your component pass in configs `debug`, `release`, `asan`, and `tsan` if there is any concurrency;
   - negative cases are tested (`EXPECT_DEATH` for aborts; the statement runs in a forked child);
   - no test is weakened, skipped or deleted to become green. A skip is allowed only for missing hardware or system resources.
5. Commit to your branch in meaningful steps. Author comes from the git config of the repository, do not change it.
   No `Co-Authored-By` or any other attribution lines in commit messages: the owner is the only author. Do not push, do not merge, do not rewrite history.
6. Use at most `-j6` for builds (`JOBS=6 scripts/test_matrix.sh`), other agents work at the same time. Do not start agents yourself.
   Tests, stress runs, benchmarks and deliberately broken builds run inside of a cgroup with a hard limit, an overrun must not
   reach the programs of the owner: `systemd-run --user --scope -q -p MemoryMax=4G -p MemorySwapMax=0 <command>`.
   Build directories stay in the worktree, not in `/tmp`, which is a small tmpfs.
7. Do not install anything into the system and do not change system settings.
8. Report: what is done, deviations from the design and why, bugs found in cuw3 code, what was not verified. Facts only, with
   test output for failures. At most 40 lines.

## Stages

### 1-foundation
Base layer and the project skeleton. Source: cuw3 `CMakeLists.txt`, `cuw3/CMakeLists.txt`, `test_matrix.sh`, `assert.hpp`,
`funcs.hpp`, `ptr.hpp`, `utils.hpp`, `list.hpp`, `bitmap.hpp`, `backoff.hpp`, tests of bitmap and funcs.
- CMake: library `cuw4` (shared by default, placeholder source until stage 5), install rules, options for tests, benchmarks,
  checks, asan, tsan. Header and test lists are globbed (`CONFIGURE_DEPENDS`), so parallel stages do not conflict in CMake files.
- One test executable per `tests/test_<component>.cpp`, shared helpers in `tests/common/`. googletest v1.17.0.
- `scripts/test_matrix.sh`: configs `debug`, `release`, `asan`, `tsan`, `static`, `nochecks`, `clang`; optional ctest filter.
- All of `base` with tests, including that disabled macros keep control flow and do not evaluate conditions.

### 2-sys
`sys/vmem`, `sys/huge_pages`, `sys/robust_lock` with tests (death of a thread, death of a process, shared visibility after fork,
decommit returns memory, hugetlb failure path). Source: cuw3 `vmem.cpp`.

### 2-atomic
`atomic/*` with single-threaded and stress tests. Source: cuw3 `atomic.hpp`, `test_atomic.cpp`.

### 2-arena
`core/chunk_header`, `core/retire_reclaim`, `core/arena_shadow`, `core/fast_arena` with tests: alignment padding, sealing, invalid,
mismatched and double free, concurrent retire + reclaim. Source: cuw3 `retire_reclaim.hpp`, `region_chunk_handle.hpp`, `fast_arena.hpp`.

### 2-options
`sys/file`, `alloc/config_parser`, `alloc/options`, `cuw4.conf` with tests: malformed input, invalid sections,
the repository config equals the defaults and lists every key. Put `RcaConfig` into `core/rca_config.hpp`, `HeapSharing` into
`sys/heap_sharing.hpp` (2-sys needs the same header: it must be exactly `enum class HeapSharing : uint32 { Private, Shared };`).

### 3-rca
`core/region_specs`, `core/region_pools`, `core/region_chunk_allocator`, `core/chunk_shadow` with tests: exhaustion, reuse, retain,
commit failure, foreign pointers, multithreaded uniqueness of chunks, stats, both sharing modes. Source: cuw3 `region_chunk_allocator.hpp`.

### 3-stores
`arena/*` with tests: exhaustive check of step-split math, randomized model tests of both stores with alignments.
Source: cuw3 `fast_arena_small_allocator.hpp`, `fast_arena_step_split_allocator.hpp`.

### 3-pool
`core/slot_pool`, `core/graveyard` with tests: elements are never lost or duplicated under stress, elements are put back repeatedly.
Source: cuw3 `thread_graveyard.hpp`, `test_thread_graveyard.cpp`.

### 4-allocator
`alloc/stats`, `alloc/thread_local_allocator`, `alloc/allocator`, `alloc/tla_view`, `alloc/tla_registry` with tests that use the
views directly, without global state: several tlas, remote frees, adoption, dying list, corrupted tla, categories, both rcas.
Source: cuw3 `allocator.hpp`, `thread_local_allocator.hpp`.

### 5-api
`cuw4.hpp`, `src/`: process state, thread guard, fork handlers, public interface, basic api tests.
Verify that no operation calls malloc (test with an interposed counter). Source: cuw3 `cuw3.cpp`.

### 6-integration
Integration and stress tests through the public api: random sizes and alignments with content verification, cross-thread frees, thread churn,
use of the allocator in late thread destructors, fork in both modes, nested fork, killed process in shared mode,
diagnostics, config file. Full test matrix. Fix the bugs found, each fix with a regression test.

### 6-benchmarks
`benchmarks/`: scenarios are separated from allocator adapters. Adapters: cuw4, glibc, tcmalloc and tbbmalloc (dlopen, skipped if missing),
cuw3 (path to the library given by a CMake option or an environment variable, built outside of the cuw3 repository).
- Speed: small, medium, mixed; lifo, fifo, random; alignments; multithreaded; producer-consumer; thread churn.
- Memory: separate program, every allocator and scenario in a fresh process: peak and final rss against live bytes;
  mixed lifetimes with everything in `general` against categories.
- Script that runs everything and prints markdown tables.

### 6-docs
`README.md`, `docs/`: architecture with layers, contract of the core, memory layout, threads and fork, configuration, diagnostics,
how to add an arena allocator. Short, checked against the code.

### 7-review
Independent review of the whole code for bugs, contract violations, memory order errors, style and dead code. Fixes with tests.
Full test matrix afterwards.

### 8-performance
Runs alone on the machine. Benchmarks, profile, improvement of hot spots found, final numbers in `docs/benchmarks.md` including the cases
where cuw4 loses.

### 9-alignment-experiment
Branch `experiment/alignment-split`: arenas are divided by alignment as in cuw3. Same benchmarks, comparison in `docs/` of that branch. Not merged.

Decisions that are still up to the owner: `OPEN_QUESTIONS.md`.

### 10-config
Sections "Build-time config", "Minimum of 32 bytes" and "Cache of chunks" of `DESIGN_POOLS.md`. All comments, docs, tests and `cuw4.conf` that mention 16 bytes.

### 10-benchmarks
Only `benchmarks/`, runs in parallel with 10-config. No final numbers, only a check that everything works.
- Speed with known lifetimes, see `OPEN_QUESTIONS.md`: most objects die soon, a few live long, 1, 4 and 12 threads. Column `cuw4+cat` for speed.
- Random replacement of objects of 16 - 64 B and of 1 - 16 KiB, for speed and memory.

### 10-perf
After 10-config and 11-benchmarks, runs alone on the machine: 11-shadow starts when it is over. Finds out with `perf` where the time goes, changes nothing in the library.
- Scenarios where cuw4 loses or behaves strangely: `small-random`, `moderate-random`, `medium-random-written`, `mixed-random`, `small-lifetimes` with and without
  categories, `small-align-any`, `small-exchange`, `large-random`, `thread-churn`; 1, 4 and 12 threads. glibc and tcmalloc for comparison.
- `perf stat`: cycles, instructions, fills from L2, L3 and memory (`ls_any_fills_from_sys.*`), misses of the tlb, page faults. `perf record`: functions and
  instructions, user and kernel separately. `perf c2c` or an equivalent for false sharing in the scenarios with frees by other threads.
- Confirm or refute with counters: `small-random` and `moderate-random` with many threads are limited by the memory, not by the allocator. The whole design of
  pools is based on this. Also: why results of `tiny-random` and `moderate-random` differ up to 2 times between runs.
- Only the measured phase counts, not the warm-up. Repeat a measurement before a conclusion is drawn from it.
- The owner allows sudo. Counters of a program work without it, so it is only for what does not: `sudo perf` for the kernel and the whole system. The benchmark
  itself never runs as root. No changes of sysctl, governor or other settings.
- Result: `docs/profile.md`, short: a list of problems with their share of time and proof, what pools will solve and what they will not, ideas for the rest.
  Commands are given, so that 16-pools-comparison repeats them for the branches with pools.

### 11-shadow
Section "Allocation shadow". Removes the old one completely, with its key and its tests. New tests: every kind of error, frees by several threads, records
left from the previous use of a chunk. A new or removed key also concerns `conf.hpp`, `custom_args` in `scripts/test_matrix.sh`,
`tests/check_build_config.sh` and the table in `tests/test_options.cpp`.

### 11-benchmarks
Only `benchmarks/`, runs in parallel with 11-shadow. A speed scenario `small-fan-out`: one thread allocates objects of 16 B - 1 KiB, all the others free them, 4 and 12
threads. In `small-pipe` there is just one thread that frees, so it does not show how threads compete for one chunk. Needed by 15-pools-direct-retire.

### 12-batch, 12-chunk-order
In parallel. Sections "Batches" and "Order of chunks". Chunk order: measure `none` against the version before, and the three orders against each other
in the memory scenarios.

### 13-pools
Branch `stage/13-pools`, merged with 19-pools. The common part of "Pools": sizes, `SegmentChunkPool`, `SegmentPool`, common beginning of chunk handles,
retire and reclaim through three levels, options. Tests of the components, also exhaustive ones for sizes and layout.

### 14-pools-simple
Branch `experiment/pools-simple` from `stage/13-pools`. `PoolAllocator` of the variant `simple` and everything that all variants share: connection to the tla, caches,
statistics, tests of the allocator with pools. Full test matrix. Not merged.

### 15-pools-grouped, 15-pools-direct-retire
In parallel after 14-pools-simple, both branches from `experiment/pools-simple`, so the connection to the tla is written once and the variants differ only in what
is compared. Not merged.

`experiment/pools-grouped`: `list_internal` and `PoolAllocator` of the variant `grouped`. Full test matrix.

`experiment/pools-direct-retire`: Section "Direct retire" of `DESIGN_POOLS.md`. Tests: chunks of different segments and sizes
in one list, a reclaim that stops in the middle of a list, a segment that becomes empty there. Full test matrix. Not merged.

### 16-pools-tuning
Branch `experiment/pools-tuning` from `experiment/pools-simple`, before the comparison. Only the part that all variants share:
- the hot path: 348 instructions per object of `small-random` instead of 262 in arenas;
- the first write to a freed chunk before the read of the retire word, found in 15-pools-direct-retire (`small-fan-out` 950 -> 730 ns there), `simple` does not have it;
- a limit of chunks per reclaim: the longest pause of `simple` is 38 ms for a million chunks, 0.15 ms with the limit in 15-pools-direct-retire;
- `small-fan-out` with 2 threads, `small-exchange` and `thread-churn` with 12: find the causes of the loss to `master`.

### 17-arena-fetch-add
Branch `stage/17-arena-fetch-add` from `master`, merged into `master` afterwards. Question 7 of `OPEN_QUESTIONS.md`, approved by the owner.
- `retire_data` becomes one `fetch_add`: an amount is never zero, so for data "not zero" means "retired". One operation, not two. Lists keep the flag and the loop.
- The contract in `core/retire_reclaim.hpp`, `docs/core-contract.md` and `DESIGN.md` describes both kinds. Look at everyone who reads the flag of an arena: reclaim, postponed
  arenas, adoption, the dying list, statistics, the amount that must not overflow.
- Tests: concurrent retire and reclaim of data, exactly one thread per round sees that it has to retire the parent, amount of zero is rejected. Broken versions must be caught.
- Measure before and after: `small-fan-out` 2, 4, 12 threads, `small-pipe`, `small-exchange`, `medium-lifo`, `small-random` with one thread.

### 17-pools-limit
Branch `experiment/pools-limit` from `experiment/pools-tuning`. The limit of pools is 4 KiB, the owner wants 8 - 16 KiB if measurements agree.
- `max_size_log2` and `max_half_size_log2` 12, 13, 14, `segment_size_log2` 18, 19, 20: speed and memory of all scenarios with objects above 4 KiB (`moderate-*`, `medium-*`, `mixed-*`), and
  the small ones must not lose. Threads 1, 4, 12. The config is enough for this.
- `PoolSizeTable` ends at 4 KiB, bigger requests take the slow way: extend it if the limit is raised.
- `mixed-replacement` has peak 320 MiB against 82 in glibc. It goes up to 256 KiB, so by bytes most of it is above 16 KiB as well: find out if 14 changes anything there, and what limits of 16 and 18
  would do. This is for the choice, not for the default.
- Choose the default, explain it with a table, change `cuw4.conf`, the defaults, tests and docs. `size_cutoff_log2` of the arenas is 14: say what is left for small arenas then.

### 17-pools-split-retire
Branch `experiment/pools-split-retire` from `experiment/pools-tuning`. Idea of the owner: threads that free into one segment compete for one retire word, give it 1, 2 or 4 words. A chunk belongs to a word by
its position. Only pools, arenas have `fetch_add`.
- Suggested form: the child of a segment pool is not a segment but a *retire slot* `{ word, next_retired }`, a segment has 1, 2 or 4 of them. The slot links itself into the list of the segment pool when its own flag
  goes up, the owner pops slots and finds the segment by the address. So there is no new level, the contract of `core/retire_reclaim.hpp` does not change, and a segment with a retired slot is not empty, so
  nothing can be released too early. A chunk always has the same slot, so a double free is still noticed. Take a better form if there is one.
- Which slot: by position (first quarter of the segment - slot 0, as the owner suggests) against interleaved (number of the chunk modulo the number of slots). Neighbours are allocated one after another and freed by
  different threads at the same time, so quarters may not help in `small-fan-out`.
- Slots on one cacheline against a line for each. The range that every free reads is on the line of the word now: try to separate them, also with one slot.
- The control without any code: `segment_size_log2` 16 and 17 give 4 and 2 times more words too. Slots must be better than that, otherwise they are not needed.
- Measure `small-fan-out` 2, 4, 12 threads, `small-pipe` (also with `cuw4-worktrees/tools/small-pipe-half-empty.patch`), `small-exchange`, `thread-churn`, and what one thread pays: `small-random`, `small-lifo`,
  `small-pair`. `perf` shows if the word of a segment is what threads wait for, or the free chunk, the word of the segment pool, the root of the tla.
- Result: a recommendation with a table. Keep the code only in the best form. A negative result is a result.

### 16-pools-comparison
After all stages 17. The owner has chosen `simple` with the chain chunk - segment - segment pool - tla, `grouped` and direct retire are dropped, their branches stay.
Runs alone on the machine. `master`, the chosen pools, glibc, tcmalloc, tbbmalloc: all scenarios, the new ones included; powers of two alone against both sets;
risks from `DESIGN_POOLS.md`.
Profile as in 10-perf, `docs/perf-protocol.md`: which of the problems found there are gone, are there new ones.
After it the pools are merged if the owner agrees, docs are updated and final numbers are measured.
- `scripts/compare/` in the branch `experiment/chunk-order`: alternating runs of several builds, ns, cycles and instructions per object, memory.
- One library file can be 5 % slower than its own copy in every run, probably because of its physical pages: compare medians over several copies of every library,
  `speed.py` uses one file per build.
- Pools solve the main problem, repeated by the coordinator, master / simple / glibc, ns: `small-random` 12 threads 204 / 38 / 27, `small-lifetimes` 12 threads
  199 / 27, but one thread is slower: `small-random` 23 / 35, `small-lifo` 17 / 23. An object takes 348 instructions instead of 262: look for what can be removed.
- Also slower with `simple`, causes not known: `small-exchange` 233 / 284 and `thread-churn` 336 / 391 with 12 threads. `small-fan-out` with 2 threads 24 / 54:
  the reclaim walks over retired chunks.
- `grouped` against `simple`, scenario `shrink` of `benchmarks/memory.cpp` in the branch `experiment/pools-grouped` (90 % of small objects die, the rest are replaced), repeated by the
  coordinator with 5 seeds, MiB after trim, `simple` / `grouped` / glibc: 64 MiB live before the deaths 48-60 / 50-72 / 31-32, 96: 40-52 / 56-102 / 46-47, 128: 33-48 / 76-121 / 61-62,
  192: 47-62 / 72-160 / 90-92. Speed is the same within 1 - 3 %. Take the scenario into the final benchmarks, with several seeds.
- Direct retire against `simple`, repeated by the coordinator, ns: `small-fan-out` 2 / 4 / 12 threads 55 / 69 / 264 -> 54 / 168 / 736, `small-pipe` 42 / 46 (2 / 12) -> 41 / 44,
  `small-exchange` 12 threads 288 -> 307, `thread-churn` 12 threads 343 -> 368. The short pause of a reclaim there comes from its limit, not from the shorter chain.
- Not verified yet: `small-random-big-heap` (handles that compete for the same sets of the cache), `[pool]` limits of 14, long stress runs (`CUW4_TEST_SCALE`).
- After the tuning, repeated by the coordinator, ns, master / `simple` / tuned / glibc: 1 thread `small-random` 22.9 / 34.5 / 24.1 / 22.7, `small-lifo` 16.5 / 23.6 / 16.7 / 25.7,
  `small-pair` 17.3 / 22.1 / 16.9 / 12.0; 12 threads `small-random` 203 / 37.7 / 26.7 / 25.4, `small-lifetimes` 198 / 28.9 / 21.4 / 19.0, `thread-churn` 292 / 342 / 267 / 410,
  `small-exchange` 232 / 281 / 188 / 116; `small-fan-out` 2 / 4 / 12 threads 24.0 / 53.2 / 33.2 / 269, 104 / 67.5 / 53.7 / 550, 376 / 263 / 273 / 4016.
  Longest pause, a million objects of 16 B - 1 KiB, ms, master / `simple` / tuned: 0.6 / 37 / 0.9. `shrink` 96 MiB after trim 72 / 46 / 28 / 46.
- `small-pipe` got slower, 2 / 12 threads: master 39.8 / 45.2, `simple` 42.4 / 45.3, tuned 54.3 / 61.3. The queue of the benchmark is always full now and its two threads fight for one
  place. If the producer waits until a half of it is free: 12.9 / 14.2, 41.8 / 45.0, 21.2 / 23.0. Both kinds belong to the comparison.
- `retired_period` is 256 instead of 64 in the tuned branch, for arenas too. `master` is measured with 64 above. The owner has to agree.
- `max_size_log2` 12 against 14: with 12 objects above 4 KiB stay on arenas, they have 80 % of the bytes of `moderate-random`.
- The number that shows if pools work: lines from memory per object of `small-random` with 12 threads, 4.6 now, 0.1 in glibc.
- `experiment/pools`, by the coordinator, with checks (the default), ns, master / pools / glibc: 1 thread `small-random` 22.9 / 25.4 / 23.0, `small-lifo` 16.8 / 17.2 / 25.4,
  `moderate-random` 71 / 82 / 140; 12 threads `small-random` 209 / 28.7 / 26.7, `moderate-random` 3873 / 132 / 185, `thread-churn` 377 / 276 / 418, `small-exchange` 179 / 170 / 122;
  `small-fan-out` 2 / 4 / 12 threads 24.0 / 35.4 / 275, 41.2 / 44.9 / 556, 131 / 189 / 4041; `small-pipe` with a half-empty queue 13.3 / 25.4, 14.6 / 28.1. Peak of memory, MiB, 64 live:
  `small-replacement` 794 / 82 / 70, `moderate-replacement` 512 / 86 / 67, `mixed-replacement` 328 / 296 / 82; `shrink` 96 after trim 72 / 28 / 46.
- `CUW4_ENABLE_CHECKS` must be the same in everything that is compared. Agents measured pools with `OFF`, the default is `ON`: `small-pipe` 21.2 -> 25.8 with pools, `small-random` 25.0 -> 26.5
  with one thread. Arenas lose only in `small-pair`, 17.8 -> 19.9.
- `moderate-random` is at the edge of L3, so anything else that runs on the machine changes it up to 5 times. 4 threads on one L3 and on two are different experiments:
  name the cpus in the description.
- `small-fan-out` is not comparable with `small-pipe`: it sums the time of both sides. With a model allocator one word per 2 MiB was only 15 - 25 % slower
  than one per 256 KiB, so the machine has to be idle. cuw3 takes 2 - 3 GiB there.
- `lifetimes` in `full` mode needs more than 4 GiB: use 9 GiB as in `docs/benchmarks.md`, or `--live 48`.

## Status

| stage | state |
| --- | --- |
| 1-foundation | done |
| 2-sys, 2-atomic, 2-arena, 2-options | done |
| 3-rca, 3-stores, 3-pool | done |
| 4-allocator | done |
| 5-api | done |
| 6-integration, 6-benchmarks, 6-docs | done |
| 7-review | done |
| 8-performance | done |
| 9-alignment-experiment | done, not merged; result: keep the current design |
| 10-config | done |
| 10-benchmarks | done |
| 11-benchmarks | done |
| 10-perf | done, see `docs/profile.md` |
| 11-shadow | done |
| 12-batch | done |
| 12-chunk-order | done, not merged: no gain, `experiment/chunk-order` |
| 13-pools | done, merged with 19-pools: `stage/13-pools` |
| 14-pools-simple | done, merged with 19-pools: `experiment/pools-simple` |
| 15-pools-grouped | done, not merged: `experiment/pools-grouped`; gives back less memory than `simple`, same speed |
| 15-pools-direct-retire | done, not merged: `experiment/pools-direct-retire`; much slower if several threads free into one chunk |
| 16-pools-tuning | done, merged with 19-pools: `experiment/pools-tuning`; faster than `simple` everywhere except `small-pipe` and `small-fan-out` with 12 threads |
| 17-arena-fetch-add | done, merged: `small-fan-out` 107 -> 58 ns with 4 threads on one L3, 108 -> 89 on two, 362 -> 196 with 12; one thread is the same |
| 17-pools-limit | done, merged with 19-pools: `experiment/pools-limit`, the limit was 16 KiB here, 19-pools has 32 KiB |
| 17-pools-split-retire | done, merged with 19-pools: `experiment/pools-split-retire`; one word per segment stays, but apart from what every free reads: `small-fan-out` 272 -> 202 ns with 12 threads, 54 -> 46 with 4. Several words (slots) are in the history: 161 with 12, everything else 1 - 5 % slower |
| 18-arena-retire-line | done, merged: the retire word of an arena in its own cacheline, a handle takes 192 bytes; `small-fan-out` 58 -> 40 ns with 4 threads, 196 -> 129 with 12, `small-exchange` 217 -> 168; one thread and a single freeing thread are the same |
| 19-pools | done, merged: tuning + limit + word of a segment, the limit of pools is 32 KiB |
| 16-pools-comparison | done: pools are merged. Against `master`: `small-replacement` 822 -> 82 MiB, `lifetimes` 4349 -> 80, `small-random` with 12 threads 203 -> 28 ns; `small-pipe` with 4 threads 15 -> 53 without checks, 41 -> 53 with them |
| 20-pool-size-function | done, merged: `experiment/pool-size-function`; the size of a pool is computed, no table, one limit `max_size_log2`. Small sizes 5 - 10 % slower, 16 - 32 KiB a third faster; clang saves fewer registers in the hot paths |
| 21-pool-strict-lists | done, not merged: `experiment/pool-strict-lists`; only partly used segments in lists: the same speed and memory, pairs of one object 2 ns slower |
| 22-pool-deferred | done, not merged: `experiment/pool-deferred`; bounded lists of freed chunks instead of lists of segments: up to 10 % faster, but 1000 objects of 1 - 8 KB allocated and then freed are 50 - 70 % slower |
| 23-segment-arenas | done, not merged as a replacement of pools, its code is used by 24: `experiment/segment-arenas`; small arenas in segments of 64 KiB instead of pools. One thread is 5 - 15 % faster, `small-pipe` 53 -> 16 ns, but `small-random` with 12 threads 32 -> 199, `small-replacement` 77 -> 423 MiB, `lifetimes` 57 -> 3276 |
| 24-short-term-segments | done, merged: `experiment/short-term-segments`; pools for `general` and `long_term`, arenas in segments of 64 KiB for `short_term`. Against arenas of 2 MiB: `small-lifetimes` with 12 threads 41 -> 22 ns, `moderate-random` with 4 1044 -> 196, 254 -> 64 MiB if 0.1 % live long; `small-random` with 12 stays at 210, pools 30 |
| 25-chunk-index | done, merged: `experiment/chunk-index`; the handle of a chunk is found by formulas only, no tables in `RegionSpecs`: 7 instructions less per object, the time is almost the same, from 1 % more to 3 % less with gcc, 1 - 5 % less with clang |
| 26-rca-no-splits | done, rejected by the owner: `experiment/rca-no-splits`; usual programs are almost the same, but threads that only take and return chunks are 36 - 205 times slower with 4 - 24 threads. Splits stay |
| 28-rca-cache | done, merged: `experiment/rca-cache`; a region keeps up to 4 released chunks committed in slots, 56 MiB at most for the main rca. `thread-churn` with 12 threads 263 -> 150 ns, `large-random` with 4 62976 -> 39603, usual scenarios are the same |
| 29-system-code | done: code that calls the system is in `.cpp` files and the library `cuw4_core`, headers do not include headers of the system |
| 30-limits-and-inlining | done: the limit of pools is 256 KiB instead of 32, `mixed-replacement` 262 -> 103 MiB, `medium-random` with 12 threads 1101 -> 186 ns, `medium-lifo` 86 -> 122; gcc has a higher limit for inlining, the build with checks is 15 - 20 % faster on small objects; the cost of the hot path by parts in `docs/profile.md`; `docs/benchmarks.md` is about pools. `cuw4_alloc_huge` is postponed |
