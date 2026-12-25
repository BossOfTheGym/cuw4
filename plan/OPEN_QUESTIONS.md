# Open questions

Decisions that are up to the owner. None of them blocks anything, the current behaviour stays until one is made.
Numbers are from `docs/benchmarks.md`.

| # | question | now | recommendation |
| --- | --- | --- | --- |
| 1 | reuse of arenas | only when completely empty | none, a change means another scheme |
| 2 | stopped process in a shared heap | others wait without a limit | keep |
| 3 | size of the chunk cache | 64 MiB or as much as is in use | none |
| 4 | `retain` by default | off | none |
| 5 | `cuw4_alloc_huge` without hugetlb pages | returns null | none |
| 6 | static library in C-only CMake projects | does not link | keep |

## 1. Reuse of arenas

An arena is used again only when everything in it is freed. This is the reason for the two main weaknesses:

- Small objects freed in random order do not scale: `small-random` takes 23 ns with one thread and 197 ns with 12, glibc 24 and 27.
- Memory: 2.5 - 12 times more than is in use if objects die in random order. 66 times if a few of many objects live long, 1.2 times if
  they have their own category.

Smaller chunks did not help with scaling. An improvement needs reuse of memory inside of an arena, so another scheme for small objects.

## 2. Stopped process in a shared heap

If a process is stopped (SIGSTOP, debugger) while it holds a lock, others may wait for it without a limit. A killed process is not a
problem, the locks are robust. The alternative is a time limit after which an allocation returns null.

## 3. Size of the chunk cache

A thread keeps unused chunks up to 64 MiB or up to the amount it has in use, whichever is greater (`cache_size_log2`). It makes medium
and mixed sizes much faster (`medium-random`: 179 ns, without the cache 4947 ns), the price is memory that is not given back at once.

## 4. `retain` by default

With `[rca] retain = on` free chunks stay committed, also after the death of a thread. `thread-churn` with 12 threads is 2.6 times faster,
`large-random` 4.8 times. The price: memory is never given back to the system, after `small-replacement` 776 MiB stay resident instead
of 78.

## 5. `cuw4_alloc_huge` without hugetlb pages

If the pool of hugetlb pages is empty, it returns null. The alternative is to take usual pages instead. Related: `[rca]` has no
`page_size_log2` key, only `[rca_huge]` has it.

## 6. Static library in C-only CMake projects

The static library needs the C++ runtime, so it does not link if a project enables only C. README describes what to do.
