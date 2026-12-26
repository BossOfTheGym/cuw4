# Diagnostics

The terms are explained in [architecture](architecture.md#terms).

## What is always checked

A free that is known to be invalid prints a message to stderr and aborts the program. Some errors are detected without
any settings:

- the pointer does not belong to cuw4;
- the pointer belongs to a chunk that is not in use;
- the pointer is not aligned to 32 bytes;
- the freed range crosses the end of the chunk or, if the chunk belongs to the calling thread, of the memory that was
  allocated from it;
- more memory is freed in an arena than was allocated;
- the memory is from a pool, and nothing that the pool gives out begins at the address, or the size and the alignment lead to another
  size of pools;
- more pieces of a segment of a pool are freed than are in use;
- another thread frees a piece of a pool that it has already freed, and the owner has not taken it back in between, or writes to it after
  that. The owner finds this out when it reclaims the memory, so the abort happens there.

This is cheap and incomplete. In particular a double free usually goes unnoticed at first, in arenas a wrong size as well. Then the
arena is reset too early, or the pool gives the same piece out twice, and memory that is still in use is given to somebody else.

`CUW4_ENABLE_CHECKS` is a build option, on by default in all build types. It adds checks of internal invariants and of
the alignment passed to `cuw4_free`. The checks above do not depend on it.

## Allocation shadow

```ini
[diagnostics]
alloc_shadow = on
```

Every chunk gets a table with a record for every 32 bytes, the minimum size of an allocation. The record that belongs to the
address of an allocation keeps its exact size and its state. Every free is verified:

```
cuw4: warning: free of 0x7f5e50000000, size 200 is rejected by the allocation shadow, allocated size is 100
cuw4: abort: size mismatch: memory was allocated with another size, at .../alloc_shadow.impl.hpp:24
```

It detects a double free, a wrong size and a pointer that was not returned by an allocation. If several threads free the
same memory at once, exactly one of them succeeds. It does not detect writes to freed memory or beyond the end of an
allocation, use AddressSanitizer for this.

Every piece of a batch has its own record, so all of this works for it too. A batch cannot be freed by one call.

Records are never erased, only overwritten, until the memory of the chunk is returned to the system:

- a free of an address where an allocation used to begin is reported as a double free, no matter how long ago it was
  freed;
- if the same address is already allocated again with the same size, the error is not detected.

A table takes a quarter of its chunk, up to 256 MiB for a chunk of 1 GiB. Physical memory is needed only for the pages with
records that have been used: big allocations have few of them.

## Chunk shadow

`chunk_shadow = on` records the owner of every chunk and aborts if a chunk gets two owners or is released by a wrong
one. It looks for errors in cuw4 itself and is useful when the allocator is being changed. It costs an atomic operation
when a chunk is taken or released.

## Statistics

`cuw4_thread_stats` describes the calling thread, `cuw4_allocator_stats` the whole heap. Fields are described in
[cuw4.hpp](../cuw4/include/cuw4/cuw4.hpp). Some hints:

- The global statistics count chunks, not allocations. Allocations are counted only per thread, and only for the calling
  one.
- Bytes of allocations are what they take: the size of the pool, or the size rounded up to 32 bytes in arenas.
- `committed` greater than `used` in a region: chunks are retained by the rca.
- `cached_chunks`: memory that threads keep for themselves.
- `postponed_arenas` that stays above zero: a thread does not keep up with what others free for it,
  `max_arenas_per_reclaim` or `max_allocations_per_reclaim` may be too small.
- `tlas_corrupted`: see [processes that end](threads-and-fork.md#processes-that-end).

## Sanitizers

With `CUW4_ENABLE_ASAN` the library tells AddressSanitizer which memory is allocated. The program must be built with
`-fsanitize=address` too. Then these errors are reported as `use-after-poison`:

- access to freed memory, until it is allocated again;
- access beyond the end of an allocation, if it does not hit the next one. There are no gaps between allocations of arenas, in pools
  the rest of the piece is a gap.
- the first 8 bytes of a freed allocation of a pool are an exception, access to them is not reported: the link to the next one is there.

If the program is built with asan and the library without it, nothing in the memory of cuw4 is reported.

asan keeps its state per process. If a process allocates memory in a shared heap and another one reads it, the read may
be reported although it is correct. So do not use asan if memory is passed between processes.

`CUW4_ENABLE_TSAN` builds the library with ThreadSanitizer.
