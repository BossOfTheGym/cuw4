# Open questions

Decisions that are up to the owner. None of them blocks anything, the current behaviour stays until one is made.
Numbers of the first questions are from the time of arenas, before the pools: `git show 123d0db:docs/benchmarks.md`.

| # | question | now | recommendation |
| --- | --- | --- | --- |
| 1 | reuse of arenas | only when completely empty | **decided**: pools for small allocations, see `DESIGN_POOLS.md` |
| 2 | stopped process in a shared heap | others wait without a limit | keep |
| 3 | size of the chunk cache | 64 MiB or as much as is in use | none |
| 4 | `retain` by default | off | none |
| 5 | **`cuw4_alloc_huge` and `rca_huge`** | about huge pages, the owner meant a persistent part | **postponed by the owner** on 2026-12-28: do not change it or build on top of it |
| 6 | static library in C-only CMake projects | does not link | keep |
| 7 | `fetch_add` in `retire_data` | **done** for arenas | none |
| 8 | smaller chunks by default | 2 - 64 MiB | decide after the pools |
| 9 | limit of pools | **decided: 256 KiB**, 32 before | none |

## 1. Reuse of arenas

An arena is used again only when everything in it is freed. This is the reason for the two main weaknesses:

- Small objects freed in random order do not scale: `small-random` takes 23 ns with one thread and 197 ns with 12, glibc 24 and 27.
- Memory: 2.5 - 12 times more than is in use if objects die in random order. 66 times if a few of many objects live long, 1.2 times if
  they have their own category.

Smaller chunks did not help with scaling. An improvement needs reuse of memory inside of an arena, so another scheme for small objects.

Decided: pools, `DESIGN_POOLS.md`. Arenas stay for `short_term` and for sizes above the limit of pools.

## 2. Stopped process in a shared heap

If a process is stopped (SIGSTOP, debugger) while it holds a lock, others may wait for it without a limit. A killed process is not a
problem, the locks are robust. The alternative is a time limit after which an allocation returns null.

## 3. Size of the chunk cache

A thread keeps unused chunks up to 64 MiB or up to the amount it has in use, whichever is greater (`cache_size_log2`). It makes medium
and mixed sizes much faster (`medium-random`: 179 ns, without the cache 4947 ns), the price is memory that is not given back at once.

`max_cached_chunk_size_log2` limits the size of a chunk in the cache in addition to the total size. By default there is no limit, another default
needs measurements.

## 4. `retain` by default

With `[rca] retain = on` free chunks stay committed, also after the death of a thread. `thread-churn` with 12 threads is 2.6 times faster,
`large-random` 4.8 times. The price: memory is never given back to the system, after `small-replacement` 776 MiB stay resident instead
of 78.

## 5. `cuw4_alloc_huge` and `rca_huge`

**Postponed by the owner on 2026-12-28.** What follows has to be decided when it is taken up again.

**The owner said on 2026-12-26 that this is not quite what was intended. Agree on the details before changing anything or building on top of it.**
The requirements are in `TASK.md`, "Additional rca", they may have to change too.

What the owner had in mind: the second rca is the **persistent** part of the heap. In the usual rca a chunk that is not cached must be decommitted. In the
second one memory is supposed to be committed all the time.

What matches: `retain = on`, the default of `rca_huge`, never decommits a released chunk.

What does not match, or is not clear:

- Persistence is only an option here, `retain` can be turned off in `[rca_huge]` and on in `[rca]`. It should probably be what the second rca is.
- The name, the function and the defaults are about huge pages, not about persistence. Huge pages would be just a property of the persistent part.
- A chunk is committed when it is used for the first time. Is this enough, or is the memory committed in advance, when the heap is created? In the latter case the
  size of the region has to be small, it is 64 GiB now.
- Who gets persistent memory: only those who call a separate function, or also usual allocations?

How it works now:

- `cuw4_alloc_huge` is a separate function and a separate category (`ArenaCategory::Huge`). It is the only one that takes chunks from `rca_huge`.
- "Huge" is about pages, not about the size of an allocation: any size is accepted, but the first allocation takes a chunk of 1 GiB.
- `rca_huge` is off by default, the function returns null then.
- Defaults: chunks and pages of 1 GiB, `retain = on`. Explicit huge pages (hugetlb) work only with `heap_sharing = shared`. In private mode, or if the
  system does not support the page size, it is usual memory.
- If the size is supported but the pool of hugetlb pages is empty, the function returns null. The alternative is to take usual pages.
- `[rca]` has no `page_size_log2` key, only `[rca_huge]` has it.
- Never tested with real hugetlb pages, the machine has none.

## 6. Static library in C-only CMake projects

The static library needs the C++ runtime, so it does not link if a project enables only C. README describes what to do.

## 7. `fetch_add` in `retire_data`

Threads that free memory of others into one chunk compete for its retire word, see `docs/profile.md`. A single `fetch_add` instead of the loop made `small-fan-out`
twice as fast (4 threads: 106 -> 56 ns, 12: 388 -> 199), one thread is not affected. The amount is never zero, so for arenas "not zero" can mean "retired"
and the flag is not needed. It has to stay one operation: with a separate one for the flag another thread could retire the arena in between and
the owner could release it. The contract of `core/retire_reclaim.hpp` changes for data, lists stay as they are. So pools gain nothing. Done in 17-arena-fetch-add.

## 8. Smaller chunks by default

`min_chunk_size_log2 = 18`, `max_chunk_size_log2 = 25`: `moderate-random` 1097 -> 311 ns with 4 threads, 3757 -> 707 with 12, but 10 - 13 % slower with one. Memory was
not measured. Pools change the picture, and the smallest chunk must not be less than a segment.

## 9. Limit of pools

On 2026-12-28 the owner raised the limit to 256 KiB (18), segments stay at 256 KiB: see "limit of 256 KiB" in `DESIGN.md`. Before that it was 32 KiB (15), decided after
the final comparison of pools. Below is what was known before both.

16 KiB solves objects of 1 - 16 KiB: 398 -> 84 MiB of memory, 3000 -> 135 ns with 12 threads. If objects of up to 256 KiB die in random order it hardly helps:
`mixed-replacement` 316 -> 296 MiB, glibc 81. With a limit of 18 it takes 112 MiB, and `medium-random` with 12 threads 182 ns instead of 1161.

The price: `medium-lifo` with one thread 119 ns instead of 79, `mixed-pipe` 70 instead of 49. Programs with a few objects take the same memory. The config is enough,
no code has to change. All numbers are in `DESIGN.md`, "limit of pools".

# Ideas to check

## Speed with known lifetimes

`cuw4_alloc_short_term` and `cuw4_alloc_long_term` were measured only for memory (`lifetimes`: peak of 74 MiB instead of 4224), not for
speed.

Guess: if short-lived objects are kept apart from long-lived ones, their arenas become completely empty sooner and are used again while
their memory is still in the cache of the processor. So categories should make allocation faster too, mostly with many threads, where
the bandwidth of the memory is the limit (see question 1).

What to do: add a speed scenario with known lifetimes to `benchmarks/speed.cpp`, most objects die soon and a few live long. Run it with 1, 4
and 12 threads: cuw4 with categories and without them, glibc, tcmalloc, tbbmalloc.

Planned as a part of the stage 10-benchmarks.

- `run.py` uses the column `cuw4+cat` only for memory, speed needs it too.
- Long-lived objects must be replaced from time to time, so that the amount of live memory stays constant. Without categories the
  memory still grows many times over it, so a memory limit for the run is needed.
- If the guess is right, it is an answer to question 1 for programs that know the lifetimes: no other scheme is needed for them.
