# cuw4: task

cuw4 is a rewrite of cuw3 (`/home/pingas/Desktop/cuw3`). cuw3 is frozen: read it, take ideas and code from it,
never modify it. This file states what the owner of the project wants. `DESIGN.md` states how it is built,
`PLAN.md` states in what order. If the files disagree, `TASK.md` wins.

## What cuw4 is

A framework for building allocators rather than a single allocator.

- The **core** is a set of algorithms, data structures and utilities: retire-reclaim, region chunk allocator (rca),
  atomic lists, arenas. The core defines a contract that an allocator and its users must obey. Examples:
  a pointer is enough to find the metadata of the memory owner; the owner of a live chunk never changes.
- The **allocator** is glue code built from the core. It must be easy to add new functions or logic to it.

## Code

- Everything is in English: code, comments, docs, scripts, commit messages.
- Readable and compact. No noise, no dead code, no speculative features. This applies to scripts, comments and docs too.
- Clear structure, clear dependencies between components. One logical unit per file, files stay small.
- Declarations and implementation are split: `file.hpp` and `file.impl.hpp`, `file.hpp` includes the impl at its end.
- Code style of cuw3: "pythonic C++". Data is separated from functionality: plain structs + views.
- Objects are trivial, they are created and destroyed through static functions of their views.
- Debug macros must not change control flow when they are disabled. Critical checks always stay enabled.
- Compile definitions reach the code through a generated `config.hpp`.

## Allocator

- Linux only.
- Interface: `allocate(size, alignment) -> ptr`, `deallocate(ptr, size, alignment)`. What was passed to allocate is passed
  to deallocate. Also a variant that returns a compact 16-byte handle: pointer 64 bits, size 48, alignment log2 8, reserved 8.
- Any combination of size and alignment within the limits is supported. Limits can be queried: min/max allocation size,
  min/max alignment. Min allocation is 16, min alignment is 16, max alignment is 4096 by default (configurable).
  Max allocation is the largest chunk. Anything beyond the limits returns nullptr.
- Categories: `general`, `short_term`, `long_term`. A category is nothing more than an additional set of arena allocators
  in the tla. The arena handle stores a type which tells what arena allocator the arena belongs to.
- Alignment is handled by the arena: `top` is moved to the aligned address, skipped bytes go to the `freed` counter.
  So arenas are not divided by alignment. The small arena allocator uses a single list, step-split uses at most 128 lists.
  Size cutoff is a property of the outer allocator, not of the arena allocator.
- Contention splitting must not leak out of the rca interface.
- Everything (allocator, metadata, all tlas, chunks) lives in one memory area.
- Nothing in the allocator may call malloc, explicitly or implicitly. Only raw unbuffered read/write system calls for io.

## Additional rca

- There is a second rca (`rca_huge`) with its own complete set of settings. It can keep released chunks committed (`retain`).
- The rca that owns a pointer is found by an address range check.
- Explicit hugetlb pages (page size other than 2 MiB) are used only in shared mode. In private mode, or if the system does not
  support the page size, the region of the second rca is mapped as usual memory. The rca is not disabled.
- 2 MiB pages are transparent huge pages (advise), they work in both modes.
- API to query page sizes supported by the system (scan of the sysfs directory, result is cached in a static variable).

## Threads and processes

- `heap_sharing = private | shared` in the config selects MAP_PRIVATE or MAP_SHARED mapping.
- private: after fork the child creates a new allocator. Its `prev_abandoned` field points to the allocator of the parent.
  The abandoned allocator may be inconsistent, its memory leaks: freeing its pointers is a counted no-op.
- shared: the state is completely shared between processes, the child gets new tlas and continues to use the same allocator.
- Tlas live in a fixed pool which grows (commits) as it is used, like an rca. Tla size is rounded up to the page.
- Every tla has a robust lock. The owner thread takes it when it gets the tla and holds it until death.
  Everybody else uses try_lock only.
- When the thread guard dies the tla goes to the dying list. Whoever inspects the list checks the lock. If the owner is truly
  dead the tla goes to the graveyard, from where it is cleaned or adopted.
- If the owner was killed in the middle of an operation (`busy` flag) the tla is marked as corrupted and never touched again.

## Statistics

- The allocator keeps global statistics about chunks and handles only.
- The tla keeps local statistics of its thread: allocated, freed, postponed, chunks and so on.
- Statistics are plain structs of fields, copied atomically field by field and returned as a struct.

## Diagnostics

- Runtime mode, enabled in the config.
- Arena shadow: every chunk has a shadow chunk with a record per allocation (relative address, size, in-use bit).
  Detects invalid free, size mismatch and double free. If records run out nothing more can be allocated from the arena.
  Assumed allocation size (defines the number of records) is configurable. The shadow lives in the same memory area.
- Chunk shadow: tracker of chunk owners in the rca.

## Config

- Read once when the allocator is created. The path comes from an environment variable. Read only with system calls.
- Format: `[section]`, `key = value` (at least one whitespace around `=`), lines starting with `#` are comments,
  blank lines are ignored. Sizes are given as powers of two (`*_log2`).
- The repository contains a config with all keys, defaults and hints in comments.

## Tests

- Every component has good tests, including negative cases. Integration tests check components together.

## Benchmarks

- Speed and memory consumption, different scenarios and patterns.
- Synthetic: the test program is written for the cuw interface (size and alignment are passed on free) and uses only what
  all allocators can do. Compare with glibc, tcmalloc, tbbmalloc and cuw3.

## Not now

malloc/free compatibility, LD_PRELOAD, intrusive labels, raw allocations bypassing chunks, Windows,
`Size{}`/`Alignment{}` wrappers, realloc.

## Experiment

After the main version works: a separate branch where arenas are divided by alignment as in cuw3, compared with the main one.
