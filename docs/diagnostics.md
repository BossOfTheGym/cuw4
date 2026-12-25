# Diagnostics

The terms are explained in [architecture](architecture.md#terms).

## What is always checked

A free that is known to be invalid prints a message to stderr and aborts the program. Some errors are detected without
any settings:

- the pointer does not belong to cuw4;
- the pointer belongs to a chunk that is not in use;
- the pointer does not have the alignment of its arena, 16 bytes or more;
- the freed range crosses the end of the chunk or, if the chunk belongs to the calling thread, of the memory that was
  allocated from it;
- more memory is freed in an arena than was allocated.

This is cheap and incomplete. In particular a double free or a wrong size usually goes unnoticed at first. Then the
arena is reset too early and memory that is still in use is given to somebody else.

`CUW4_ENABLE_CHECKS` is a build option, on by default in all build types. It adds checks of internal invariants and of
the alignment passed to `cuw4_free`. The checks above do not depend on it.

## Arena shadow

```ini
[diagnostics]
arena_shadow = on
```

Every arena gets a table with a record per allocation: address, size, in use or not. Every free is verified:

```
cuw4: warning: free of 0x7ef744000000, size 200 is rejected by the arena shadow
cuw4: abort: size mismatch: memory was allocated with another size, at .../fast_arena.impl.hpp:19
```

It detects a double free, a wrong size and a pointer that was not returned by an allocation. It does not detect writes
to freed memory or beyond the end of an allocation, use AddressSanitizer for this.

When an arena is reset its records are forgotten. A second free that comes after that is reported as an invalid one. If
the same address is already allocated again with the same size, the error is not detected.

The number of records is fixed: one per `2^shadow_alloc_size_log2` bytes of the chunk, 64 by default. A record takes 8
bytes, so the table takes 1/8 of the chunk. When the records are over, nothing more is allocated from this arena even if
it has space. If most allocations are smaller than 64 bytes, a smaller value uses fewer chunks but bigger tables: with 4
a table takes 1/2 of the chunk.

## Chunk shadow

`chunk_shadow = on` records the owner of every chunk and aborts if a chunk gets two owners or is released by a wrong
one. It looks for errors in cuw4 itself and is useful when the allocator is being changed. It costs an atomic operation
when a chunk is taken or released.

## Statistics

`cuw4_thread_stats` describes the calling thread, `cuw4_allocator_stats` the whole heap. Fields are described in
[cuw4.hpp](../cuw4/include/cuw4/cuw4.hpp). Some hints:

- The global statistics count chunks, not allocations. Allocations are counted only per thread, and only for the calling
  one.
- `committed` greater than `used` in a region: chunks are retained by the rca.
- `cached_chunks`: memory that threads keep for themselves.
- `postponed_arenas` that stays above zero: a thread does not keep up with what others free for it,
  `max_arenas_per_reclaim` may be too small.
- `tlas_corrupted`: see [processes that end](threads-and-fork.md#processes-that-end).

## Sanitizers

With `CUW4_ENABLE_ASAN` the library tells AddressSanitizer which memory is allocated. The program must be built with
`-fsanitize=address` too. Then these errors are reported as `use-after-poison`:

- access to freed memory, until it is allocated again;
- access beyond the end of an allocation, if it does not hit the next one. There are no gaps between allocations.

If the program is built with asan and the library without it, nothing in the memory of cuw4 is reported.

asan keeps its state per process. If a process allocates memory in a shared heap and another one reads it, the read may
be reported although it is correct. So do not use asan if memory is passed between processes.

`CUW4_ENABLE_TSAN` builds the library with ThreadSanitizer.
