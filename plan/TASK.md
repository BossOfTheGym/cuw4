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
  Code that needs headers of the system is in `.cpp` files, headers do not include them.
- Code style of cuw3: "pythonic C++". Data is separated from functionality: plain structs + views.
- Objects are trivial, they are created and destroyed through static functions of their views.
- Debug macros must not change control flow when they are disabled. Critical checks always stay enabled.
- Compile definitions reach the code through a generated `config.hpp`. Default values of the runtime config and the tunable constants can be set
  when the library is built. They are collected in `conf.hpp`, components do not keep their own.

## Allocator

- Linux only.
- Interface: `allocate(size, alignment) -> ptr`, `deallocate(ptr, size, alignment)`. What was passed to allocate is passed
  to deallocate. Also a variant that returns a compact 16-byte handle: pointer 64 bits, size 48, alignment log2 8, reserved 8.
- Any combination of size and alignment within the limits is supported. Limits can be queried: min/max allocation size,
  min/max alignment. Min allocation is 32, min alignment is 32, max alignment is 4096 by default (configurable).
  Max allocation is the largest chunk. Anything beyond the limits returns nullptr.
- Categories: `general`, `short_term`, `long_term`. A category is nothing more than an additional set of arena allocators
  in the tla. The arena handle stores a type which tells what arena allocator the arena belongs to.
- Alignment is handled by the arena: `top` is moved to the aligned address, skipped bytes go to the `freed` counter.
  So arenas are not divided by alignment. The small arena allocator uses a single list, step-split uses at most 128 lists.
  Size cutoff is a property of the outer allocator, not of the arena allocator.
- Small allocations are served by pools, see below. `short_term` stays on arenas.
- `alloc_batch(count, size, alignment)`: several equal allocations next to each other in one operation. Each of them is freed separately, by any
  thread, as a usual allocation. One thread allocates, others free, nobody has to know who is the last.
- The size of a chunk that a thread may keep in its cache is limited by the config, in addition to the total size.
- Arenas (and pools later) can be grouped by the size of their chunks, with a preference for small or for big chunks. The chunks that are not
  preferred starve, become empty and are given back sooner.
- Contention splitting must not leak out of the rca interface.
- Everything (allocator, metadata, all tlas, chunks) lives in one memory area.
- Nothing in the allocator may call malloc, explicitly or implicitly. Only raw unbuffered read/write system calls for io.

## Pools

The rule "metadata is separate from memory" is given up for pools: handles of segments are at the beginning of a chunk.

- `PoolAllocator` manages segment pools, `SegmentPool` manages the memory of a chunk of the rca, `SegmentChunkPool` gives out chunks
  of one size from one segment. Reclamation goes the same way: chunk -> segment -> segment pool -> tla.
- A chunk of the rca is divided into segments of equal size, 256 KiB for example. The handles of segments (128 bytes, two cachelines, the
  second one is private to the owner) are at the beginning of the chunk, the number of a handle is the number of its segment. A segment that is
  completely taken by handles is not used, a segment that is taken partly is used if at least one chunk fits.
- Max alignment does not exceed the size of a segment.
- Sizes are powers of two and half-steps (3/4 of a power of two). These are two separate lists, at first each had a limit of
  its own in the config, now there is one limit for both (stage 20). An allocation goes to the smaller one of its two bins.
- An empty segment can be used for another size. Segments never move between chunks of the rca. Full segments are in no list.
- At most one freed allocation and at most one empty segment are cached. What other threads have freed is never cached.
- Two variants are built in separate branches and compared, the owner chooses:
  1. simple: a list of segments per size, segments of all chunks are mixed. A new segment is taken from the hot segment pool, the first one
     in the list of pools.
  2. grouped: in the list of every size the segments that belong to one chunk of the rca are a continuous range. A segment pool keeps the head
     and the tail of its range for every size (2 sets x 16 sizes x 2 pointers = 512 bytes at the beginning of the chunk). List operations
     on ranges are a separate component, `list_internal`.
- Try powers of two alone and together with half-steps.
- One more experiment in its own branch: the chain of reclamation is shorter by one link. An allocation is retired directly to the handle of the chunk of the
  rca, the owner finds out during reclamation how much memory there is under the pointer.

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
- Allocation shadow: every chunk has a table with a record of 8 bytes for every 32 bytes (min allocation) of the chunk. It is the same for arenas,
  pools and batches. The place of a record follows from the address, so there is always a record and nothing is searched for. A record
  keeps the exact size and the state. Detects invalid free, size mismatch and double free. Memory for the table is not economized.
  The shadow lives in the same memory area.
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
