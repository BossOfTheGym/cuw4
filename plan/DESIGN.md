# cuw4: design

Interfaces below are the agreement between stages that are developed in parallel. Names and semantics are binding.
Private helpers are up to the author. If an interface turns out to be wrong, change it here in the same commit and say so
in the report.

This file describes what is built. What is going to be built is in `DESIGN_POOLS.md`: a stage that finishes a part of it moves that part here.

## Style

- Namespace `cuw4`, macros `CUW4_*`. C++20, gcc and clang, no exceptions, no RTTI, no iostream, no allocation.
- 4 spaces, `PascalCase` types, `snake_case` functions and fields, `conf_*` constants, trailing `_` for internal functions.
- `struct Thing` is data. `struct ThingView { ...; Thing* thing{}; }` is functionality. Trivial accessors may stay in the data.
- `ThingView::create(Memory memory, const ThingConfig& config) -> ThingView`, falsy view on failure. Views convert to bool.
- Shared fields are plain fields accessed through `std::atomic_ref`. Every shared field has a comment `// atomic`.
- Memory orders are explicit and justified by a short comment where it is not obvious.
- Comments explain why, not what. State contracts at the top of the file. No banners, no history, no jokes.
- `file.hpp`: declarations and contracts. `file.impl.hpp`: definitions (`inline` or templates). Tiny headers may skip the impl.
- Headers do not include headers of the system. Code that needs them is in `cuw4/src/<layer>/<file>.cpp`, its header has no impl.
- Headers use `#include "cuw4/<layer>/<file>.hpp"`.

## Layers

A layer may include only layers above it in this list.

| layer | directory | content |
| --- | --- | --- |
| base | `cuw4/include/cuw4/base` | types, config, macros, bits, pointers, list, bitmap, raw io |
| sys | `.../sys` | vmem, huge pages, file reading, robust lock |
| atomic | `.../atomic` | lock-free lists and stacks, relaxed counters |
| core | `.../core` | chunk header, retire-reclaim, allocation shadow, fast arena, segment pools, rca, chunk shadow, slot pool, graveyard |
| arena | `.../arena` | arena stores (list, step-split bins), the arena allocator template, the pool allocator |
| alloc | `.../alloc` | options, stats, tla, allocator, glue views, process state, thread guard, fork handlers |
| api | `.../cuw4.hpp`, `cuw4/src` | public C interface |

Only `alloc/process.hpp` has global state. Everything below it is testable in isolation. There are two libraries:

- `cuw4_core` (`cuw4::core`), static: `cuw4/src/base` and `cuw4/src/sys`, everything there that calls the system.
- `cuw4` (`cuw4::cuw4`), shared or static: `cuw4/src/*.cpp` and `cuw4/src/alloc`, linked with `cuw4_core`. The shared one does not
  export internal functions, so the tests are linked with `cuw4_core` too.

Everything else is header-only.

## base

- `typedefs.hpp`: `uint8..uint64`, `int8..int64`, `uint`, `uintptr`, `ptrdiff`, concepts `Integer`, `UnsignedInteger`.
- `config.hpp`: generated from `config.hpp.in`. `CUW4_VERSION*`, `CUW4_ENABLE_CHECKS` (0/1), `CUW4_BUILD_TYPE` and the build-time config.
- `conf.hpp`: compile-time constants, all in one place.
  - Fixed: `conf_cacheline = 64`, `conf_min_alloc_size = 32`, `conf_min_alignment = 32`, `conf_handle_size = 192`, `conf_max_regions = 8`,
    `conf_max_splits_log2 = 4`, `conf_owner_alignment = 64`, `conf_max_chunk_size_log2 = 30`, `conf_checks_enabled`.
  - Tunable: `conf_config_variable`, `conf_min_chunk_size_log2`, `conf_max_region_size_log2`, `conf_arena_list_probes`,
    `conf_chunk_share_log2`, `conf_graveyard_slots`. Constants that follow from an algorithm or a format stay in their components.
  - `conf_default_<section>_<key>`: initial values of `AllocatorOptions`.
- `cancellation.hpp`: `CancellationGuard` forbids cancellation of the thread in a scope. Everything that calls open, read, write or
  close holds it: a thread cancelled there would leave locks and tlas in the middle of an operation.
- `raw_message.hpp`: `RawMessage` builds a message in a fixed stack buffer (`append(std::string_view)`, `append(const char*)`,
  `append(uint64)`, `append_hex(uint64)`, `append(const void*)`, truncates on overflow), `text()` returns it.
- `raw_io.hpp`: `write_text(int fd, std::string_view text)` writes with write(2), preserves errno.
- `assert.hpp`:
  - `CUW4_CHECK(cond, msg)`: critical, always enabled, aborts with file, line, condition and message.
  - `CUW4_ABORT(msg)`: always enabled, noreturn.
  - `CUW4_ASSERT(cond, msg)`: enabled by `CUW4_ENABLE_CHECKS`. When disabled the condition is type-checked, not evaluated.
  - `CUW4_FAILS(cond, msg)`: expression equal to `!(cond)`, always evaluated, reports the failure only when checks are enabled.
    Used as `if (CUW4_FAILS(memory.fits<T>(), "invalid memory")) { return {}; }`, so control flow never depends on the build.
  - `warn(std::string_view msg)`: non-fatal message. Composed messages: `warn(message.text())`.
- `sanitizers.hpp`: `poison_memory(ptr, size)`, `unpoison_memory(ptr, size)`, `tsan_acquire(ptr)`, `tsan_release(ptr)`,
  no-ops without the corresponding sanitizer. `conf_asan_enabled`, `conf_tsan_enabled`.
- `bits.hpp`: from cuw3 `funcs.hpp`: `is_pow2`, `intlog2`, `intpow2`, `mulpow2`, `divpow2`, `modpow2`, `align`, `align_down`,
  `is_aligned`, `is_alignment`, `bitmask`. Only what is used. Binary operations are done in the common type of the arguments.
- `ptr.hpp`: `advance_ptr`, `subptr`, `field_to_obj` + `cuw4_field_to_obj`, `PackedPtr<bits>`: pointer + small data in low bits.
- `memory.hpp`: `Memory {ptr, size}` with `from`, `fits<T>()`, `fits(size, alignment)`.
- `list.hpp`: intrusive doubly linked list from cuw3, reduced to what is used: `ListEntry`, plain pointers, no ops.
  Entries that are not in a list are zeroed. Getters return nullptr when there is no entry.
- `bitmap.hpp`: `Bitmap<bit_capacity>` from cuw3, same rule: `set`, `unset`, `get`, `get_first_set(start)`.
- `backoff.hpp`: `SimpleBackoff` from cuw3.

### Build-time config

    cmake -DCUW4_<NAME>=<value>  ->  config.hpp (generated)  ->  conf.hpp (types, static_assert)  ->  everything else

- `cuw4/build_config.cmake`. A key of `cuw4.conf` gives the variable `CUW4_<SECTION>_<KEY>`. `cuw4.conf` is read by cmake, it is the only
  place with the standard defaults. Tunable constants with their standard values are listed in the cmake file.
- A new key is added to `cuw4.conf`, `conf.hpp`, `AllocatorOptions` and `visit_options`.
- An empty variable stands for the standard value, so an old build directory does not keep an old default.
- An invalid value is an error: the format is checked by cmake, limits of constants by `conf.hpp`, limits of defaults by the functions that also
  validate the config file (`static_assert` in `options.impl.hpp`).
- The defaults of `[allocator]` must fit any valid rca, so `size_cutoff_log2` and `max_alignment_log2` do not exceed `conf_min_chunk_size_log2`.
  The defaults of `[pool]` and `[segment_arena]` must fit only the defaults of the other sections.
- The installed `cuw4.conf` shows the defaults of the build.
- Tests: the config `custom` of `scripts/test_matrix.sh` runs everything with other values, `tests/check_build_config.sh` tries invalid ones.

## sys

```cpp
enum class HeapSharing : uint32 { Private, Shared };

// kind of pages that back a range
enum class VMemPages : uint32 { Regular, TransparentHuge, HugeTlb };

struct VMemRange { void* ptr{}; uint64 size{}; };

uint64 vmem_page_size();
VMemRange vmem_reserve(uint64 size, uint64 alignment, HeapSharing sharing); // empty on failure
bool vmem_release(VMemRange range);
bool vmem_commit(void* ptr, uint64 size, HeapSharing sharing);
bool vmem_decommit(void* ptr, uint64 size, HeapSharing sharing);
bool vmem_advise_huge(void* ptr, uint64 size);
// replaces a part of a shared reserved range by an explicit hugetlb mapping
bool vmem_map_hugetlb(void* ptr, uint64 size, uint64 page_size_log2);
bool vmem_populate(void* ptr, uint64 size); // MADV_POPULATE_WRITE: lack of huge pages is an error, not SIGBUS
```

- private: `mmap(PROT_NONE, MAP_PRIVATE|MAP_NORESERVE)`, commit = mprotect(RW), decommit = MADV_DONTNEED + mprotect(NONE).
- shared: `mmap(RW, MAP_SHARED|MAP_NORESERVE)`. mprotect is per process, so commit is a no-op, decommit = MADV_REMOVE.
  The range is excluded from core dumps (MADV_DONTDUMP): the system allocates every page of shared memory that it dumps, so a crash of
  one process would commit the whole heap.
  The mapping starts exactly at the aligned address: shared memory gets transparent huge pages only if its offset is aligned too.
- hugetlb: whole region mapped up front with NORESERVE, commit = `vmem_populate`, never decommitted.
- `huge_pages.hpp`: `const HugePageSizes& system_huge_page_sizes()`, scans `/sys/kernel/mm/hugepages` with open/getdents64
  (opendir allocates), cached in a function static. `HugePageSizes { uint64 sizes_log2[8]; uint64 count; bool contains(uint64) }`.
  The parsing of a directory name is a separate testable function.
- `file.hpp`: `FileContent read_file(const char* path)`: fstat, vmem allocation of the file size, read loop, `text()` as
  `std::string_view`, `release()`. Falsy with errno on failure, an empty file is a success.
- `robust_lock.hpp`: `RobustLock` over a robust pthread mutex, process-shared if the heap is shared.
  `RobustLockView::create(memory, sharing)`, `try_lock() -> RobustLockStatus {Acquired, OwnerDead, Busy}`, `unlock()`,
  `holder()`: id of the thread that holds the lock, zero if there is none or it is dead.
  OwnerDead means the caller owns the lock and the mutex is already made consistent. Calls `tsan_acquire(lock)` on OwnerDead.
  `RobustLock` is opaque memory for the mutex, its size is verified in `robust_lock.cpp`.
  A held lock is hidden from tsan (`tsan_hide_lock`): a forked child inherits a copy of its state that is never updated.
- `thread.hpp`: `yield_thread()`.

## atomic

`Traits {LinkType, null_link}` are common for all three containers. Contracts are at the top of each file.

- `atomic_list.hpp`: `AtomicListHead<Traits>` (empty by default) and `AtomicListView<Traits> {head}`: versioned 32+32 Treiber stack over
  indices, `push(node, backoff, ops)`, `pop(backoff, ops)`. Nodes must always stay readable. Keep the ABA note.
- `atomic_bump_stack.hpp`: `AtomicBumpStackView<Traits> {top, limit}`: `bump()`. `top` never exceeds `limit`.
- `atomic_push_snatch_list.hpp`: `AtomicPushSnatchList<Traits> {head}`: `push(list_head, backoff, ops)`, `snatch()`, skip pointers as in cuw3.
- `counter.hpp`: `counter_add(uint64&, uint64)` / `counter_sub` for a single writer (relaxed load + store),
  `shared_counter_add` / `shared_counter_sub` (relaxed fetch_add), `copy_counters<T>(const T&) -> T`: field by field relaxed copy
  of a struct that consists of uint64 fields only, `reset_counters(T&)`.

## core

### chunk header, `core/chunk_header.hpp`

`ChunkHeader`: owner pointer + 6-bit type, first field of every chunk handle. Written before the chunk is published, immutable
while it is live, so reads are not atomic. Keep this contract in the comment.

### chunk handle, `core/chunk_handle.hpp`

`ChunkHandle {header}` is the first field of every handle, now of `FastArena` and `SegmentPool`. Every handle has three cachelines: what all threads read, what only the
owner uses, the retire word and `next_retired`. The link is at the same place in all kinds, so the tla has one list of retired chunks, the type in the header tells what
a chunk is. `ChunkRetireOps` links them in `retire_ptr`, `RetiredChunks { ChunkHandle* head; pop(); }` is the list taken from the root. What the retire word
holds depends on the kind.

### retire-reclaim, `core/retire_reclaim.hpp`

Port of cuw3 with one flag. `RetireReclaimPtr` = 64-bit word, not zero means "retired", `RetireReclaimView { RetireReclaimPtr* entry; }`:

```cpp
RetireReclaimPtr reclaim();        // takes the content, the resource stays retired: the flag is raised
RetireReclaimPtr reclaim_reset();  // takes the content, the resource is not retired anymore: the word is zero
bool try_reset();                  // not retired anymore if there is no content
RetireReclaimPtr retire_ptr(void* resource, Backoff&&, Ops&&); // returns the previous value
RetireReclaimPtr retire_data(uint64 amount); // amount is not zero, critical check
bool any_retired() const;
```

- A list needs the flag and a loop with compare-and-swap: the flag tells a retired resource with an empty list from one that is not retired.
- An amount needs neither: it is never zero, so one `fetch_add` both adds it and tells if the resource was retired. The bit of the flag stays reserved, so
  `reclaim`, `try_reset` and the readers of the word are the same for both kinds.
- The flag must not be raised by a second operation: the resource could be retired by another thread and released by the owner in between.

Rewrite the explanation from cuw3: short, structured, complete.

### fast arena, `core/fast_arena.hpp`

`FastArena` is 192 bytes and lives in the chunk handle. Three cachelines:
1. `ChunkHandle`, range: immutable, read by all threads;
2. list entry, `top`, `freed`, range: only for the owner;
3. retire word, next retired: written by all threads that retire memory. It was in the first one before, but every retire reads the owner from the
   header, so threads that retire into one arena missed twice.

The range (memory, size, records of the shadow, nullptr when diagnostics are off) is
immutable and stored twice, so the owner and the threads that retire memory do not share a cacheline.

```cpp
struct FastArenaConfig { void* owner; uint32 type; void* memory; uint64 memory_size; Memory shadow; };

void* allocate(uint64 size, uint64 alignment); // nullptr if it does not fit
bool can_allocate(uint64 size, uint64 alignment) const;
void divide(void* ptr, const BatchLayout& batch); // owner, right after allocate(batch.total_size(), alignment)
void deallocate(void* ptr, uint64 size);       // owner
RetireReclaimPtr retire(void* ptr, uint64 size); // not owner
void reclaim();                                // owner: moves the retired amount to freed
void reset();                                  // requires resettable()
bool resettable() const;                       // freed == top
bool empty() const;                            // top == 0
uint64 remaining() const;
```

- Sizes are rounded up to `conf_min_alignment` inside. `top` is always a multiple of it.
- Alignment padding goes to `freed`. `freed <= top` is a critical check.
- asan: the memory is poisoned on creation and on free, unpoisoned on allocation.
- `BatchLayout {count, size, stride}`, `total_size() = (count - 1) * stride + size`. `divide` turns an allocation into `count` usual ones: gaps go to
  `freed`, the record of the whole is replaced by a record for every piece. Without diagnostics only the gaps are left to do.

### allocation shadow, `core/alloc_shadow.hpp`

One table for a chunk, the same for everybody who divides chunks: arenas, batches and segments. It knows nothing about them.

```cpp
struct AllocRecord { uint32 size; AllocState state; };        // 8 bytes, AllocState { NeverUsed, Freed, InUse }, NeverUsed is zero
constexpr uint64 alloc_shadow_size(uint64 memory_size);       // a quarter of the memory

struct AllocShadowView {                                      // a pair of pointers, whoever divides the chunk builds it when it is needed
    static AllocShadowView create(Memory memory, Memory table); // Chunk::memory and Chunk::shadow, the content is not changed
    void record_alloc(const void* ptr, uint64 size);          // owner, aborts if the record is in use: memory is given out twice
    void record_free(const void* ptr, uint64 size);           // any thread, aborts unless the record is {size, InUse}
    const void* memory; AllocRecord* records;
};
```

- The record of an allocation is `records[(ptr - memory) / 32]`, it keeps the exact size. The caller checks the range and the alignment of the pointer.
- A free is one exchange with `{size, Freed}`, the previous record is checked afterwards. A record belongs to one allocation only, so nobody
  competes for it in a correct program. Exactly one of several simultaneous frees succeeds. Everything is relaxed.
- **Order: first the shadow, then the memory is given back** (added to `freed`, pushed to a list, retired). Until then the allocation counts
  as used, so neither the chunk nor its shadow can disappear.
- **The table is never reset.** An arena is reset, a segment changes its size and a chunk changes its user only when nothing in it is in use.
  So no old record can be taken for a live allocation. Only the message may be inexact: "double free" instead of "invalid free".
- `memory` is always the beginning of the chunk, also if a part of the chunk is taken by handles: their records are never used.

### segment pools

Memory of a single allocation is reused. Which segment gives out a chunk is decided by `PoolAllocator`, see "arena".

| name | what |
| --- | --- |
| chunk of the rca | what `RegionChunkAllocator` gives |
| segment | part of it of a fixed size, `segment_size_log2` (18) |
| chunk (of a pool) | one allocation |
| `SegmentPool` | handle of a chunk of the rca, 192 bytes, in the usual place outside of the chunk |
| `SegmentChunkPool` | handle of a segment, 256 bytes, at the beginning of the chunk of the rca |

    root (tla) <- segment pool <- segment <- chunk

**Sizes, `core/pool_size.hpp`.** Two lists with one limit, up to 16 powers of two and 14 half-steps below the greatest of them:

    size      = (half ? 3 : 1) << shift,    shift = 5 ... 20, for half-steps 5 ... 18
    alignment = 1 << shift
    powers of two: 32, 64, 128, ...         half-steps: 96, 192, 384, ...

- There is no size 48: its natural alignment is 16, less than the minimum. Sizes from 33 to 64 bytes go to 64.
- `PoolSize` is one byte, the index: 0 - 15 powers of two, 16 - 29 half-steps, 30 is "no size". The place in a list is `shift - 5`.
- `full_size(size, alignment)`: the size rounded up to the alignment, at least 32. Zero if the size or the alignment is zero or if it does not fit into 64 bits, so
  the only comparison `full - 1 < limit` rejects everything that pools do not serve.
- `PoolSize::at_least(full)`: the smallest size for it. Let `2 << s < full <= 4 << s`, then the candidates are the half-step `3 << s` and the power `4 << s`, the half-step is
  taken if it is enough. The alignment needs no check: `full` is a multiple of it, and there are no multiples of `2 << s` or more between `2 << s` and `3 << s`, so if the
  half-step is taken the alignment is at most `1 << s`. There is no table, see "function instead of the table" below.
- `PoolConfig::find(size, alignment)`: both together, empty if there is no such size. An alignment that is not a power of two is not noticed.
- On the sizes of the benchmarks (log-uniform) rounding costs about 39 % with powers of two alone and 18 % with half-steps.

**Layout, `core/segment_layout.hpp`.** Pure math.

    chunk of the rca:  | handles of all segments | reserved | chunks of segment 0 ... | segment 1 | segment 2 | ...

- Segment = `(ptr - chunk) >> segment_size_log2`, its handle has the same number.
- `reserved_size` is a parameter: place behind the handles for whoever manages segments.
- Chunks are numbered from the beginning of the segment: `address = segment + number * size`. The first number that can be used is stored in the
  handle: 0, or the first one behind what is taken. So the formula is the same for all segments and alignment follows by itself.
- A segment that is completely taken is never used, neither is its handle. At most one segment is taken partly, it is skipped for sizes that do not fit.

**Segment, `core/segment_chunk_pool.hpp`.** Gives out chunks, knows nothing about other threads.

- Private line: list entry, free chunks, `top`, number of used chunks, a copy of the range. Next to it the line of the shared range, which is only read. Then a pair of lines for
  the retire word (first and last retired chunk, their number) and next retired. Cpus fetch lines in pairs, so what other threads write is in no pair with the private line.
- `SegmentRange`: memory, records of the shadow, first and end number, inverse of the odd factor of the size, shift, size. It changes only while the
  segment is empty.
- Free chunks are linked through their own memory, 8 bytes at the beginning. Under asan the link is readable, the rest is poisoned.
- `number = rotr32(offset * inverse, shift)`: one multiplication instead of a division. An address that is not the beginning of a chunk gives a number
  above `end`, so one comparison with `first` and `end` verifies everything. The owner compares with `top` instead of `end`.
- Every free also verifies that the request leads to the size of the segment. A double free without the shadow is found only if more chunks are freed than
  are in use, or if other threads free a chunk twice before the owner reclaims it.
- `allocate = take + begin_use`, `deallocate = end_use + put`. `end_use` does the checks, the shadow and the poisoning, `put` gives the chunk back. A chunk that is
  cached somewhere else stops in between: it is freed for the shadow, but its segment counts it as used. Nobody does it now.
- `take` prefetches the next free chunk for writing and clears the link of the one it gives out, see the marks below.

**Segment pool, `core/segment_pool.hpp`.** Gives out segments: `acquire(PoolSize)`, `release(segment)`, `segment(ptr)`.

- First line, read by every free: common beginning, memory, records of the shadow, layout. Second line: the retire word, list entry, free segments, the first segment that was never
  used, number of used ones. The owner needs the second line only when a whole segment is given out or released.
- Segments that were used before go first, the last released one is the first of them.
- Handles of segments that nobody uses are zeroed: all of them when the pool is created, one when it is released. So they have no chunks and any free into them
  is rejected, by any thread, without knowing what is in use.
- `full()`: all segments are in use. A pool that is not full may still have no segment for a size.
- asan: the handles are in memory that another process may have used as a part of an arena, and poisoning is local to a process. So `segment(ptr)` and
  `RetiredSegments::pop` unpoison the handle, access to a link of a chunk unpoisons the link, and whoever claims a tla of a dead thread calls
  `PoolAllocatorView::unpoison_handles`.

**Three levels, `core/segment_retire.hpp`.** `retire_chunk` retires a chunk to its segment and, if the segment was not retired, the segment to the pool. If its result is
not `retired()` the caller retires the pool to the tla, exactly as an arena. `reclaim_segments(pool)` takes the list of segments, `reclaim_chunks(segment)` gives the chunks
back and returns their number.

- `RetiredChunkList` is what the word of a segment holds: `| first 21 | last 21 | number 21 | flag |`, chunks are numbers. So the owner links the last chunk to its free ones and
  does not read the list. For retire-reclaim it is data that is not a sum, `retire_update` (`retire_data` is a case of it). Arenas and their contract are not concerned.
- 21 bits are enough for segments of 64 MiB. What does not fit is not counted: the word is `| first + 1 | 0 | flag |` and the owner walks through the list.
- A chunk that is retired twice makes the list a circle, and the number is wrong. Links of retired chunks are marked with the lowest bit, the last one points to itself and has
  two marks. A thread that retires a chunk takes its first word with an exchange and leaves a mark there. If the word was a marked address in the segment already, the chunk is
  suspected and the list is not counted anymore: the owner walks through it, finds the end or aborts because there are more chunks than used ones. An allocation removes the mark.
  An exchange and not a load, because of two threads that free the same chunk at once. It costs nothing that can be measured.

### rca, `core/region_specs.hpp`, `core/region_pools.hpp`, `core/region_chunk_allocator.hpp`, `core/chunk_shadow.hpp`

```cpp
// core/rca_config.hpp, together with RcaDiagnostics and
// const char* rca_config_error(const RcaConfig&): the reason why the config is invalid or nullptr
struct RcaConfig {                    // the same struct describes both rcas
    uint64 region_size_log2, min_chunk_size_log2, max_chunk_size_log2, splits_log2, page_size_log2;
    bool retain;
    uint64 region_cache_size_log2;
};
struct ChunkLocation { uint32 region, chunk, handle; };
struct Chunk { void* memory; uint64 size; Memory handle; Memory shadow; ChunkLocation location; explicit operator bool; };

// memory the rca lives in, carved out of the area by the caller
struct RcaLayout { uint64 regions_size, regions_alignment, handles_size, links_size, shadow_size, owners_size; };
RcaLayout rca_layout(const RcaConfig&, const RcaDiagnostics&);

// RegionChunkAllocatorConfig: both configs, sharing, Memory for every part of the layout. handles, links and owners are committed by
// the caller, owners are zeroed. regions and shadow are only reserved
RegionChunkAllocatorView::create(Memory memory, const RegionChunkAllocatorConfig& config);

Chunk allocate(uint32 region, uint32 hint);   // committed chunk or empty, also empty if region >= num_regions()
void deallocate(const Chunk& chunk, uint32 hint); // to a slot, otherwise decommits unless retain
void trim();                                  // decommits chunks in slots, unless retain
Chunk locate(const void* ptr) const;          // ptr must belong to the rca
bool owns(const void* ptr) const;
uint32 find_region(uint64 size) const;        // smallest chunk that fits, num_regions() if none
uint32 num_regions() const;
uint64 max_chunk_size() const;
VMemPages pages() const;                      // pages that are really used
ChunkShadowView chunk_shadow() const;         // falsy if it is off
RcaStats stats() const;
```

- One region per chunk size, all regions have equal size, so everything is found with shifts, there are no tables.
- A chunk is aligned to its size. A handle is a 192-byte cell with the same index as the chunk. Chunks are numbered like nodes of a binary heap: a region of `n` chunks
  has the indexes `[n, 2n)`, see "chunk index (stage 25)" below.
- Shadows of all regions take equal space too, as much as the first region needs. No other one needs more. Gaps appear only if a quarter of the smallest chunk is less than a
  page, that is with chunks of 4 and 8 KiB, which only tests use.
- Splits are internal. `hint` (tla id) selects where to start. The split of a chunk is computed from its index.
- A region has up to 4 slots for released chunks that are still committed, see "slots of a region (stage 28)" below. They are tried first.
- Other free chunks of a split are in one of three places: list of committed chunks, list of decommitted chunks, fresh ones that were never
  used. Committed chunks of all splits are tried first, so they are found even if nothing else can be committed (empty hugetlb pool).
  If commit fails the chunk goes to the decommitted list and the allocation fails. A link is a plain `uint32`.
- Hugetlb chunks are always retained.
- The allocation shadow of a chunk (a quarter of its size, but at least a page) is committed and decommitted together with it. It is zeroed when
  it is committed for the first time or again, a retained one keeps its records.
- Chunk shadow: array of owners, `set_owner(handle, owner)` / `reset_owner(handle, owner)` / `owner(handle)`, critical checks.
  The user of the rca calls them: after allocation and before deallocation.
- `RcaStats`: per region: total, used, committed chunks. Shared counters of a split live in the cacheline of its lists, updated only
  on chunk allocation and deallocation.
- asan: handles of released chunks are poisoned in a private heap.

### slot pool, `core/slot_pool.hpp`

Fixed-capacity pool of equally sized slots (tlas) committed on first use. Free slots are kept in an atomic list.

```cpp
struct SlotPoolConfig { uint64 slot_size, capacity; HeapSharing sharing; void* slots; void* links; };
uint64 slot_pool_links_size(uint64 capacity);   // links must be committed and zeroed, slots must be reserved
void* allocate();               // nullptr if exhausted or commit failed
void deallocate(void* slot);
uint32 index(const void* slot) const;
void* slot(uint32 index) const; // nullptr if the slot has never been committed
uint32 used_bound() const;      // slots with a greater or equal index have never been used
```

Slots stay committed and readable after deallocation. A slot is zeroed when it is allocated for the first time, later its content is
kept. A process killed inside of `allocate` or `deallocate` loses one slot: it is neither free nor owned.

### graveyard, `core/graveyard.hpp`

`GraveyardEntry {next, skip}` is embedded in the tla. `Graveyard`: `conf_graveyard_slots` cacheline-sized atomic pointer slots +
overflow + dying list (AtomicPushSnatchList). The overflow is a queue of two AtomicPushSnatchLists: `incoming` and `outgoing`.

`put_dead(entry, hint)`: CAS into an empty slot, otherwise overflow. `take_dead(hint)`: visits all slots and the overflow in a circle,
hint selects the first place. Exchange from a slot; from the overflow one element is taken, the rest is spread over empty slots.
`put_dying(entry)`, `snatch_dying()`, `next_dying(entry)`. Every element is handed to exactly one taker.

- Whoever inspects dead elements and puts them back increments the hint every time, then every element is reached. If the overflow was
  visited only when all slots are empty, or was a stack, 16 tlas with long-lived memory would hide all the others from cleaning.
- `take_dead` may return nullptr while another thread moves elements.
- A process killed while it holds a snatched list loses it: `snatch_dying`, or `take_dead` before the rest of the overflow is back.
  The registry of tlas recovers them.

Known bug in the cuw3 test to avoid: the branches of the chaos test are swapped, elements are never put back.

## arena

A store keeps arenas of one arena allocator. Every arena is in exactly one place: current, or some list.
The contract is in `arena/arena_store.hpp` together with the concept `ArenaStoreView`.

- Only the current arena may be empty, it is never replaced while it is empty. Otherwise an empty arena could get into a list and
  nobody would ever free to it, so it would never be returned.
- `release` makes the arena current if there is none or if it has more than twice as much space left as the current one.

```cpp
FastArena* acquire(uint64 size, uint64 alignment); // extracted arena that can serve the request, nullptr if none
void release(FastArena* arena);                    // puts it back
void extract(FastArena* arena);
FastArena* current() const;
uint64 num_arenas() const;
```

- `arena/arena_list.hpp`, `ArenaList`: current arena + spare list + exhausted list. No cutoff, no alignment. The head of the spare
  list is probed a bounded number of times, arenas probed in vain go to the tail so that they do not hide the others.
  An arena goes to the exhausted list if the request is more than twice its remaining size.
- `arena/step_split.hpp`: pure math, size <-> bin index, short explanation from cuw3 with a diagram.
  8 splits, 14 steps + zero step + 1 = 121 bins for any max chunk size of at least 2 MiB (every second bin of the first two steps is never used then). The size is given to
  `StepSplitBinsView::create`.
- `arena/step_split_bins.hpp`, `StepSplitBins`: current arena + bins + bitmap. Search uses the worst case
  `size + alignment - conf_min_alignment` if `alignment > conf_min_alignment`, so a found bin always satisfies the request.
- `arena/arena_allocator.hpp`, `ArenaAllocatorView<StoreView>`:

```cpp
void* allocate(uint64 size, uint64 alignment);                      // nullptr: a new arena is needed
void* allocate_from(FastArena* arena, uint64 size, uint64 alignment); // new arena, becomes a part of the store
FastArena* deallocate(FastArena* arena, void* ptr, uint64 size);    // returns the arena if it is not needed anymore
FastArena* reclaim(FastArena* arena);                               // same, for retired memory
FastArena* take_idle();                                             // extracts the empty current arena, if any
```

An arena that became resettable is reset. If it is the current one it stays in place, otherwise it is extracted and returned.
`allocate_from` aborts if the arena cannot serve the request: the caller chooses an arena of a sufficient size.

### pool allocator, `arena/pool_allocator.hpp`

The counterpart of an arena allocator for segment pools, one per category that uses pools. The interface is the same, but there is a `PoolSize` instead of
the alignment, and the caller does `find` once per operation. The order of segments is decided only here.

```cpp
void* allocate(uint64 size, PoolSize pool_size);                          // nullptr: a new segment pool is needed
void* allocate_from(SegmentPool* pool, uint64 size, PoolSize pool_size);  // new segment pool, becomes a part of the allocator
SegmentPool* deallocate(SegmentPool* pool, void* chunk, uint64 size, PoolSize pool_size); // returns the pool if it is not needed anymore
Reclaimed reclaim(SegmentPool* pool);                                     // same for retired chunks, {released, bytes}
SegmentPool* take_idle();                                                 // gives up the caches, to be repeated until nullptr
```

- Lists: segments of every size, segment pools that are not full. What comes back is put to the head, the head is used. No order (variant "simple").
- A full segment stays in its list until an allocation comes across it. A free puts it to the head if it is not in the list.
- One empty segment of every size is kept (`IdleSegment`): it stays in the list too, at the end, and counts as used in its pool. Any other one returns to its pool at once.
- Allocate: first segment of the list that is not full -> free segment of the first pool that has a suitable one.
- If the tla cannot get a new chunk of the rca it takes the idle segments back with `take_idle`, then they can get any size.
- A reclaim works on one segment pool and releases it at most once, after its last segment.

What was tried and is slower, ns per object, medians:

- A cache of chunks, one per size: for every free, as it was designed, `small-random` 40 instead of 35, `small-lifetimes` 33 instead of 25. Only on the edges, when a segment is full
  or about to become empty: `small-random` 27.4 instead of 25.2, every allocation has to look there. Segments that stay in their lists on both edges do not need it.
- One idle segment for all sizes, as it was designed: `small-pipe` 72 with 12 threads instead of 47. What other threads free comes back in portions, a whole segment at a time
  becomes empty, and with 14 sizes most of them went through their pool: a segment gave out 2.5 chunks between two such trips.
- An idle segment that any other size may take before a new segment pool is needed: `small-pair` 25.7 instead of 18.5, 14 sizes take it from each other.

First measurement, 2026-12-26, before stage 16: ns per object, before (`master`) / with pools / pools turned off / glibc, medians of 9 runs over 3 copies of the library,
default config, checks off.

| scenario | 1 thread (2 for the last two) | 12 threads |
| --- | --- | --- |
| small-random | 23.6 / 34.5 / 22.6 / 22.8 | 203 / 37.6 / 204 / 25.6 |
| small-lifo | 16.6 / 23.1 / 16.9 / 25.7 | 18.4 / 25.4 / 18.7 / 29.3 |
| small-fifo | 16.6 / 23.1 / 16.9 / 25.7 | 18.4 / 25.3 / 18.7 / 29.4 |
| small-pair | 17.4 / 22.2 / 17.6 / 12.1 | 19.1 / 24.2 / 19.3 / 13.2 |
| small-pipe | 37.5 / 42.1 / 41.6 / 281 | 46.0 / 45.6 / 48.0 / 303 |
| small-fan-out | 24.1 / 53.4 / 24.7 / 268 | 373 / 263 / 369 / 4023 |

- `small-random` with 12 threads: 4.62 / 0.105 / 4.59 / 0.15 lines from memory per object.
- With one thread pools take 5 - 11 ns more: 348 instructions per object instead of 262, `find` in both operations and a handle per segment that is
  not always in L1.
- `small-fan-out` with 2 threads: more than a half of the time of the allocating thread is the walk over the lists of retired chunks, they are in the cache of
  the other core. Arenas get only a number of bytes. There is no walk anymore, see below.
- Peak of memory in MiB: `small-replacement` 824 / 80 / 824 / 69, `mixed-replacement` 328 / 320 / 328 / 82. In the latter almost all bytes are in objects above 4 KiB.

### pools after tuning (stage 16)

ns per object, `master` (arenas) / "simple" before the tuning / after / glibc, medians of 9 runs over 3 copies of the library, default config, checks off. Threads are pinned, cpus
0 - 5 and 6 - 11 have different L3.

| scenario | 1 thread | 12 threads |
| --- | --- | --- |
| small-random | 22.5 / 34.3 / 23.5 / 22.6 | 203 / 37.9 / 26.6 / 25.5 |
| small-lifo | 16.6 / 22.9 / 16.5 / 25.5 | 18.5 / 25.3 / 18.4 / 29.0 |
| small-pair | 17.4 / 22.2 / 17.0 / 12.1 | 19.2 / 24.3 / 18.7 / 13.2 |
| small-lifetimes | 22.4 / 25.0 / 18.4 / 16.5 | 200 / 28.4 / 21.5 / 18.8 |
| thread-churn | 73.5 / 66.4 / 57.5 / 76.1 | 296 / 340 / 265 / 410 |
| medium-lifo | 71.6 / 73.9 / 72.7 / - | |
| mixed-lifo | 41.5 / 47.6 / 39.9 / - | 301 / 298 / 283 / - |

| scenario | 2 threads, one L3 | 2 threads, two L3 | 4 threads | 12 threads |
| --- | --- | --- | --- | --- |
| small-pipe | 38.5 / 42.1 / 54.4 / 282 | 130 / 133 / 163 / 737 | | 45.4 / 45.6 / 61.5 / 300 |
| small-fan-out | 24.1 / 53.2 / 32.7 / 270 | 65.4 / 174 / 110 / 627 | 104 / 67.8 / 53.4 / - | 377 / 262 / 276 / 4016 |
| small-exchange | 53.4 / 68.3 / 48.3 / 27.0 | | 66.8 / 90.7 / 60.6 / 32.5 | 235 / 281 / 190 / 117 |
| mixed-exchange | | | | 488 / 487 / 451 / - |

- `small-random` with one thread: 262 / 348 / 239 instructions, 109 / 163 / 113 cycles per object.
- MiB after `trim` in `shrink`, medians of 5 seeds: 96 MiB 72 / 46 / 28 / 47, 192 MiB 72 / 52 / 44 / 92. Peak of `small-replacement` with 64 MiB: 792 / 82 / 82 / 70.
- `master` has `retired_period = 64` here. With 256 its `small-exchange` is 226 with 12 threads, `small-fan-out` 22.7 with 2.

What was done, every step alone is in the message of its commit:

- Table of sizes, one lookup instead of `find`.
- `cuw4_alloc` and `cuw4_free` contain only the hot path of pools, `allocate_from_pools` and `deallocate_to_pools`. Everything else is in functions that end them (tail calls), so
  the hot path saves no registers for them and has no stack protector. Requests that do not go to pools must leave it early: at first `medium-lifo` lost 6 %.
- The loops of retire work with integers instead of `RetireReclaimPtr`: gcc protected the stack of every free into another tla because of the address of the expected value.
- Full and idle segments stay in their lists, no cache of chunks. Shrink of the heap leaves less memory: segments that lose a chunk now and then do not come to the head anymore.
- Retired chunks come back without a walk.
- The next free chunk is prefetched for writing.
- No pause between attempts to retire a chunk or a segment: `small-fan-out` 290 -> 271 with 12 threads. It is still 5 % behind the version with the walk there, threads that free faster
  collide more often on the word of a segment.
- `retired_period` is 256 instead of 64. After every reclaim other threads go through the whole chain once again, and with 64 operations there are one or two chunks per segment to
  collect. This was the main cost of `small-exchange`. Arenas gain up to 6 % as well.

Causes, by `perf`:

- `small-exchange` with 12 threads, "simple": 28 % of the time was the walk, 21 % allocation, mostly the link of a chunk that is in the cache of another core. The rest is the benchmark
  itself, its objects come from other cores.
- `thread-churn` with 12 threads: 47 % was allocation, half of it waited for the link of a chunk that the previous thread had freed. Without the walk it is faster than arenas.
- `small-pipe` with 2 threads became slower, 42 -> 54: the thread that allocates is faster than the one that frees now, so the queue of the benchmark is always full and
  both threads fight for its last place. If the first thread waits until a half of the queue is free, `small-pipe` takes 21.6, 41 before the tuning and 13.6 with arenas (40 in the usual
  benchmark). A free into a pool of another thread writes to the freed memory, a free into an arena does not, this difference remains.

The longest pause of a thread after another one has freed 1000000 objects, ms, "simple" / tuned / master, `scripts/compare/pause.cpp`: 32 B 33.5 / 0.012 / 0.007, 1 KiB 44 / 1.9 / 1.9,
200000 objects of 4 KiB 10.5 / 1.5 / 1.4. What is left is the release of chunks of the rca, the same as in arenas. So `max_allocations_per_reclaim` from `experiment/pools-direct-retire`
is not needed: a reclaim takes a time proportional to the number of segments. Only a double free, or data of the program that looks like a mark, brings the walk back.

What did not help:

- A table for the split of a chunk (`handle_shifts` in `RegionSpecs`): 7 instructions less, but `small-lifo` 16.2 -> 17.9, one more load in the chain that the free waits for.
- Prefetch of the freed chunk at the beginning of a free into another tla: no difference.
- An exponential backoff in the retire loops: `small-fan-out` 35 - 40 % slower. A prefetch of the word for writing: no difference.
- `retired_period = 1024`: `small-exchange` 179 instead of 197 with 12 threads, `small-fan-out` 35 instead of 38. Not taken, memory that is not needed anymore would come back later.

### limit of pools (stage 17)

The limit is 256 KiB now, see "limit of 256 KiB" below. This is how it was chosen before.

There were two limits then, for powers of two and for half-steps, now `max_size_log2` is the limit of both (stage 20). They were 12, then 14, and 15 after the final comparison, see the end of this section. The same library with different configs, L is the value of both limits, S is `segment_size_log2`.

Peak of memory in MiB, 64 MiB of live objects, one thread, medians of 5 seeds (2 for arenas), transparent huge pages are on. Without them everything is 3 - 18 MiB less.

| scenario | arenas | L 12 | 13 | 14 | 16 | 17 | 18 | glibc |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| moderate-replacement, 1 - 16 KiB | 524 | 398 | 280 | 84 | 84 | 86 | 86 | 67 |
| mixed-replacement, 16 B - 256 KiB | 330 | 316 | 310 | 296 | 238 | 186 | 112 | 81 |

ns per object, medians over 3 copies of the library, S is 18. Threads are pinned, 4 are on one L3, 12 on two.

| scenario, threads | arenas | L 12 | 13 | 14 | 16 | 18 | glibc |
| --- | --- | --- | --- | --- | --- | --- | --- |
| moderate-random, 1 | 84 | 85 | 93 | 90 | 91 | 93 | 140 |
| moderate-random, 4 | 1139 | 922 | 416 | 98 | 97 | 95 | 150 |
| moderate-random, 12 | 3731 | 2979 | 2015 | 135 | 133 | 134 | 181 |
| mixed-random, 1 | 123 | 117 | 108 | 113 | 93 | 70 | 140 |
| mixed-random, 4 | 201 | 177 | 177 | 168 | 142 | 98 | 161 |
| mixed-random, 12 | 441 | 417 | 387 | 372 | 303 | 199 | 208 |
| medium-random, 1 | 204 | 204 | 210 | 209 | 191 | 134 | 370 |
| medium-random, 12 | 1137 | 1145 | 1137 | 1161 | 857 | 182 | 922 |
| medium-lifo, 1 | 79 | 79 | 79 | 79 | 93 | 119 | 26823 |
| mixed-lifo, 1 | - | 44 | - | 46 | - | 51 | - |
| mixed-lifo, 12 | - | 290 | - | 277 | - | 94 | - |
| mixed-pipe, 12 | - | 47 | - | 49 | - | 70 | - |
| small-random, 12 | - | 29 | - | 29 | - | - | 27 |

- 14 and not 13: with 13 a half of the memory of `moderate-*` is still in arenas. The limits of both sets go together: half-steps up to 3 KiB only cost 10 MiB more in
  `moderate-replacement`, powers of two up to 8 KiB only 98 more.
- Why it is faster with many threads: `moderate-random` with 12 threads takes 60 lines from memory per object with 12, 41 with 13 and 0.8 with 14, glibc 0.6. New objects
  get the memory of those that were just freed. `mixed-random`: 9.8 with 12, 9.0 with 14, 3.9 with 18, glibc 3.8.
- Small sizes do not notice the limit. The row `moderate-random` with one thread is without the bigger table, with it 14 loses nothing, see below.
- 14 is of little use for `mixed-replacement`: 94 % of its bytes are in objects above 16 KiB. An arena is held until its last object dies, with n objects of random lifetimes
  this takes 1 + 1/2 + ... + 1/n times longer than one object lives. A chunk of 2 MiB has room for about 24 objects of 16 - 256 KiB, this gives 3.8. Smaller chunks for
  arenas (`min_chunk_size_log2` 20 or 19) give 279 and 280 instead of 296, no cache of chunks does not help. Only a limit of 18 solves it.
- 18 is slower if one thread frees the last allocated object first or if another thread frees everything: `medium-lifo` 79 -> 119 with one thread, `mixed-pipe` 49 -> 70 with 12.
  With 12 threads `medium-lifo` is faster, 287 -> 134. It is not the default, the owner decides, see `OPEN_QUESTIONS.md`, question 9.
- Segments of 512 KiB and 1 MiB: `small-random` with one thread is about 5 % faster, but `moderate-random` with 12 threads takes 135 / 140 / 224 and they need more memory, see below.

A program with a few objects, MiB: 1 object of every size up to 16 KiB, all of them written. Every size in use takes a segment, but only touched pages are resident, or
whole huge pages. `scripts/compare/few.cpp`.

| threads | huge pages | glibc | arenas | L 12, S 18 | 14, 18 | 14, 19 | 14, 20 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | always | 0.1 | 4.0 | 8.0 | 8.1 | 12 | 20 |
| 12 | always | 0.7 | 28 | 76 | 76 | 124 | 220 |
| 12 | never | 0.7 | 0.9 | 1.4 | 1.5 | 1.5 | 1.6 |

The higher limit costs nothing here: the segments for 6, 8, 12 and 16 KiB fit into one more chunk, and the arena of small objects is not needed anymore. With
objects up to 256 KiB it is the same for limits 12 ... 18 (10 MiB with one thread, 100 with 12). Bigger segments do cost.

`size_cutoff_log2` stays 14. Small arenas of the categories with pools get only batches now, those of `short_term` and `huge` work as before.

`PoolSizeTable` covers 16 KiB instead of 4, 512 bytes. ns for a pair of allocate and free, before / after: 6000 bytes 16.4 / 9.6, 8 KiB 16.4 / 10.1, 100 bytes 9.5 / 9.5.
`moderate-random` with one thread, L 14: 680 -> 611 instructions, 93 -> 84 ns. `small-*`: 3 instructions more, the same time. If every lookup compares the alignment with its
limit, small sizes lose 9 instructions, 1 - 4 %.

The final comparison (2026-12-27, all scenarios, medians of 7 runs) had 14 and 15. 15 is the default now, the owner decided. 14 / 15:

- `mixed-replacement` 294 / 270 MiB, `waves` 154 / 150.
- ns: `mixed-random` 94.5 / 91.8 with one thread, 158 / 150 with 4, 347 / 320 with 12; `medium-random` 1059 / 957 with 12.
- Slower: `medium-lifo` 71 / 77 and `medium-fifo` 71 / 77 with one thread, `mixed-pipe` 45 / 49 with 12.
- `small-*`, `tiny-*` and `moderate-*` are the same.

`PoolSizeTable` still covered 16 KiB, this is what was measured. Requests above it took the slower lookup.

### function instead of the table (stage 20)

The owner did not want a table: the size is computed by `PoolSize::at_least`, both lists have one limit, all sizes up to the limit take the hot path. Medians of 9 runs over
3 copies of every library, no checks, ns / instructions per object. The first four rows are pairs of allocate and free of one size, `scripts/compare/fixed.cpp`.

| scenario | table, gcc | function, gcc | table, clang | function, clang | gperftools |
| --- | --- | --- | --- | --- | --- |
| 100 B | 9.3 / 189 | 10.3 / 201 | 11.1 / 214 | 11.3 / 210 | 3.8 / 73 |
| 6000 B | 9.3 / 189 | 10.3 / 201 | 11.1 / 214 | 11.2 / 210 | 5.1 / 79 |
| 20000 B | 14.9 / 317 | 10.2 / 201 | 20.2 / 391 | 11.2 / 210 | 5.1 / 79 |
| 32768 B | 15.2 / 317 | 10.3 / 201 | 20.2 / 391 | 11.3 / 210 | 5.1 / 79 |
| `small-pair` | 18.0 / 258 | 19.5 / 270 | 19.1 / 284 | 20.2 / 280 | 13.0 / 154 |
| `small-lifo` | 17.6 / 232 | 18.8 / 244 | 19.2 / 260 | 20.5 / 256 | 12.3 / 135 |
| `small-random` | 24.7 / 243 | 27.0 / 255 | 28.8 / 271 | 28.0 / 268 | 17.0 / 141 |
| `moderate-random` | 82.7 / 581 | 83.7 / 593 | 84.8 / 609 | 84.7 / 607 | 74.6 / 479 |
| `medium-lifo` | 78.4 / 404 | 77.2 / 378 | 94.2 / 535 | 86.9 / 465 | 119.1 / 215 |

- Small sizes lose 1 - 2 ns per pair, 5 - 10 %, sizes of 16 - 32 KiB win a third.
- The loss is one instruction, `bsr`: it is slow on this cpu (Zen 3). With `-mlzcnt` the function was within 1 - 4 % of the table. The library is built for any x86-64, so this
  is not the default.
- Other forms of the function (a test of the second highest bit, one test for both conditions of the alignment) have fewer instructions but take the same time. The clear one stays.
- `PoolSize::sizes_`, the bytes for the statistics, is still an array: computing them is 1 - 5 % slower.
- clang saved six registers and had a stack protector in both hot paths, because rare calls return into them. With `CUW4_RARE_CALL` (`preserve_most`) there
  is no protector and three and five registers are left: 12.2 -> 11.2 ns for a pair, `small-lifo` 22.3 -> 20.5. This is in the column of the function only, without it the
  function costs clang 1 - 3 ns, more than gcc. gcc does not need it. clang is still 1 - 13 % slower than gcc.

### chunk index (stage 25)

The start of the handles of a region was a load from a table (`first_handle` in `RegionSpecs`) in every free, and the load needed the region first. Now chunks are numbered like
nodes of a binary heap, `index = ((offset mod 2^R) + 2^R) >> (m + region)`, R is `region_size_log2`, m is `min_chunk_size_log2`. The region of an index is its highest bit.

From the pointer to the handle in `cuw4_free`, gcc, no checks:

| | before | after |
| --- | --- | --- |
| instructions, `owns` included | 22 | 16 |
| loads before the header of the chunk | 6, one of them needs the region | 6, all are constants from one cacheline |
| cycles of the longest chain, by latencies of Zen 3 | about 11 | 7 |

Small things in the same place: `owns` compares the region and not the offset, `locate` needs this shift too. The handle is not compared with `nullptr` for the second time. The header of
the chunk is read once and not twice. All fields for this are in the first cacheline of the rca.

Medians of 9 runs over 3 copies of every library, no checks, ns / instructions per object, 4 threads are on one L3:

| scenario, threads | before, gcc | after, gcc | before, clang | after, clang | gperftools |
| --- | --- | --- | --- | --- | --- |
| 100 B, 1 | 10.2 / 201 | 10.2 / 194 | - | - | 3.8 / 73 |
| `small-pair`, 1 | 20.1 / 270 | 19.4 / 263 | - | - | 12.9 / 154 |
| `small-lifo`, 1 | 18.4 / 243 | 18.2 / 236 | 20.2 / 256 | 19.3 / 249 | 12.2 / 135 |
| `small-random`, 1 | 26.1 / 254 | 26.4 / 247 | 27.3 / 267 | 27.0 / 261 | 17.1 / 141 |
| `medium-lifo`, 1 | 79.4 / 378 | 78.0 / 369 | - | - | 119.3 / 215 |
| `mixed-random`, 1 | 92.8 / 284 | 90.3 / 277 | - | - | 45.8 / 163 |
| `small-pair`, 12 | 21.0 | 21.0 | - | - | 34.7 |
| `small-lifo`, 12 | 20.3 | 19.8 | 22.2 | 21.2 | 40.9 |
| `small-random`, 12 | 28.8 | 28.5 | 30.1 | 29.4 | 33.7 |
| `small-exchange`, 4 | 58.6 | 58.1 | - | - | 29.7 |
| `small-pipe`, 4 | 55.8 | 56.1 | - | - | 84.9 |

- 7 instructions less per object, the time with gcc is from 1 % more to 3 % less, with clang 1 - 5 % less. This is close to the noise: runs of one library differ by 5 - 10 %.
- The indexes below the last region are not used, `2^(R - m - last region)` of them. A shift of the array would save these addresses, but it would be needed for handles, links and owners
  separately, and it saves no physical memory.
- `(offset + 2 * 2^R) >> (m + region)` needs no `mod`, the ranges of regions do not overlap either. Not taken: there are gaps between them and the array is 1.5 times longer, while `mod` is
  computed in parallel with the region and does not make the chain longer.

### slots of a region (stage 28)

With `retain = off` a chunk that returns to the rca is decommitted, and the next one is committed and faulted in. The kernel does this under a lock of the
process. So a region keeps a few chunks as they are, in slots like the ones of the graveyard: a slot is a `uint32` with the index of a chunk or empty.

- Take: read the slot, exchange it with empty if there is something. Put: read the slot, compare-and-swap from empty to the index. If all slots
  are taken the chunk goes the old way. The first slot is selected by `hint` (tla id).
- A put does not exchange a taken slot with the new chunk: that would write to a slot every time, and the old chunk would have to be decommitted anyway.
- No ABA: nothing depends on what was read before the exchange, and a put needs only an empty slot, all empty slots are the same.
- `region_cache_size_log2 = 24`: 16 MiB for a chunk size, at most 4 slots. It gives 4 slots for 2 and 4 MiB, 2 for 8, 1 for 16, none above: 8 + 16 + 16 + 16 =
  56 MiB at most. `[rca_huge]` has no slots.
- Slots are not used by hot paths, they have their own cachelines, 2 KiB per rca.
- A chunk in a slot is still counted as used by the counters of its split, `stats()` subtracts the taken slots. So a chunk passes with one atomic operation.
- `trim()` empties the slots. It is called by `cuw4_reclaim` and before an allocation fails.
- A thread killed in the middle loses only the chunk that it was putting or taking.
- With `retain = on` there are no slots. The lists of 16 splits cost 15 - 30 ns per pair and threads do not meet there, with slots 12 threads
  fought for 4 words: 26 -> 777 ns.

gcc, no checks, medians, ns. `one split` is the same library with `splits_log2 = 0`:

| scenario, threads | before | slots | slots, one split | gperftools |
| --- | --- | --- | --- | --- |
| `small-lifo` 1 | 18.2 | 18.2 | 18.2 | 12.7 |
| `small-random` 1 | 26.1 | 26.2 | 25.7 | 16.9 |
| `small-random` 12 | 29.2 | 29.6 | 29.2 | 33.8 |
| `thread-churn` 12 | 263 | 150 | 150 | 331 |
| `medium-random` 12 | 1022 | 983 | 1033 | 4562 |
| `mixed-random` 8 | 230 | 229 | 230 | 665 |
| `mixed-exchange` 8 | 455 (319 - 569) | 320 (298 - 374) | 349 (333 - 369) | 220 |
| `large-random` 4 | 62976 | 39603 | 40294 | 18569 |
| `medium-random` 12, no cache of the tla | 52724 | 9338 | 9164 | 4534 |

Threads that only take and return chunks, ns per pair, chunks are not touched:

| threads | before | slots | slots, one split | before, `retain` | after, `retain` | one split, `retain` |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | 2830 | 9 | 9 | 15 | 15 | 15 |
| 4 | 16120 | 9 | 9 | 15 | 15 | 609 |
| 12 | 89490 | 80 | 78 | 19 | 22 | 5356 |

- It helps where chunks go through the rca: threads that start and exit, objects of megabytes, tlas without a cache. The cache of the tla
  hides the rca in the rest.
- `shrink`: 8 MiB more resident at the end, 120 instead of 111. The same after a trim.
- With the default config splits are not needed anymore in these tests. With `retain = on` they are, so they stay.

### limit of 256 KiB (stage 30)

The owner allowed to raise the limit and the size of segments on 2026-12-28. The library of `123d0db` with different configs, no checks, medians of 4 runs over 2 copies, another
program took one core meanwhile. L is `max_size_log2`, S is `segment_size_log2`, ns per object:

| scenario, threads | L 15, S 18 | L 17, S 19 | L 18, S 18 | L 18, S 19 | L 18, S 20 | gperftools |
| --- | --- | --- | --- | --- | --- | --- |
| medium-random, 1 | 256 | 188 | 138 | 128 | 131 | 133 |
| medium-random, 12 | 1101 | 614 | 186 | 176 | 181 | 4635 |
| mixed-random, 1 | 131 | 105 | 63 | 61 | 74 | 64 |
| mixed-random, 12 | 378 | 277 | 217 | 223 | 235 | 1622 |
| moderate-random, 12 | 131 | 136 | 132 | 135 | 197 | 175 |
| medium-lifo, 1 | 86 | 113 | 122 | 123 | 124 | 120 |
| mixed-lifo, 1 | 65 | 67 | 58 | 54 | 54 | 56 |
| mixed-pipe, 12 | 53 | 61 | 69 | 68 | 71 | 1586 |
| thread-churn, 12 | 176 | 217 | 175 | 219 | 281 | 347 |

Peak of memory, MiB, 64 live, medians of 3 seeds:

| scenario | L 15, S 18 | L 18, S 18 | L 18, S 19 | L 18, S 20 | glibc |
| --- | --- | --- | --- | --- | --- |
| mixed-replacement | 262 | 103 | 97 | 94 | 82 |
| waves | 145 | 151 | 152 | 151 | 126 |
| shrink, after trim | 20 | 20 | 25 | 24 | 32 |
| small-, moderate-replacement, lifetimes, remote-free, dead-threads | the same | the same | the same | up to 6 more | |

- 18 it is. The price is known: `medium-lifo` 86 -> 122 with one thread, `mixed-pipe` 53 -> 69 with 12, there arenas are better. Both stay at the level of tcmalloc or ahead of it.
- Segments stay at 256 KiB, though the greatest pool has one object per segment then. 12 runs over 3 copies, S 18 / 19: `thread-churn` 183 / 234 with 12 threads, 78 / 86 with 4;
  `small-random` 41.5 / 40.7, `small-lifo` 18.3 / 18.7, `small-lifetimes` 20.8 / 20.7 with one thread, this is noise. Bigger segments give only 7 % in `medium-random`
  and 6 MiB in `mixed-replacement`.
- `[segment_arena]` is not changed: objects of short-term allocations above 32 KiB still go to usual arenas.

### bit pools (experiment)

A draft, branch `experiment/bit-pools`, 2026-12-28. It is not finished: the tests are not adapted (`SegmentLayout::fits_all` has one more parameter) and were not run.

- **Groups**, `PoolGroup`: a chunk of the rca is divided into segments of one size, 16 KiB for sizes up to 96 bytes, 64 KiB up to 768, `segment_size_log2` (19) for the rest.
- **Free segments are bits** of the segment pool, two words, so there are at most 128 segments. The one with the least number is given out first.
- **Rare transitions**: a segment that was full returns to its list when 1/8 of it is free, not after the first free. A free compares the number of used chunks with
  `SegmentChunkPool::wake`, nothing else.
- **Shared segments**: before a new chunk of the rca is taken a size tries free segments of other groups, if one of them has room for 8 - 4096 chunks.
- **Chunks as bits**, `-DCUW4_EXP_BITS`: the owner thread allocates and frees through a bit field, what other threads retire is still a list and is put to the segment as a whole.
  `-DCUW4_EXP_WORD`: a whole word is taken at once. Both are off, see below.

One thread, one size, up to 1000 objects and 4 MiB, minima of 8 runs, ns. `bits` was measured before segments were shared:

| | stage 30 | lists | bits |
| --- | --- | --- | --- |
| random, 64 B | 11.1 | 11.6 | 14.5 |
| random, 512 B | 17.4 | 12.2 | 15.2 |
| random, 4 KiB | 20.1 | 12.9 | 15.6 |
| random, 64 KiB | 20.0 | 21.1 | 23.5 |
| random, 256 KiB | 17.2 | 21.1 | 23.5 |
| lifo, 64 B | 10.2 | 10.3 | 13.0 |
| lifo, 128 KiB | 31.0 | 23.8 | 25.3 |

- The gain comes from the rare transitions: 0.5 - 0.7 branch misses per pair before, 0.1 after. Groups without them were up to 1.5 times slower than stage 30.
- 4000 objects of 64 bytes: 13 before, 15 now. With segments of 256 KiB for all small sizes it is still 13.
- Bits take about 37 instructions per pair more than a list. A whole word at once saves 10 - 13 of them and adds 0.25 branch misses, it is not faster than a list either.
- `thread-churn` with 12 threads: 185 in stage 30, 251 with groups, 167 with shared segments.
- Peak of memory, MiB, stage 30 / now: `small-replacement` 78 / 83, `moderate-replacement` 85 / 90, `mixed-replacement` 105 / 107, `waves` 151 / 163.
- The machine was in use, differences of a few % mean nothing.

**Known problem**: an allocation may fail although segments that wait for their 1/8 have free chunks. They are in no list, so nobody looks into them.
Bits need at most 512 chunks per segment, not every config gives that.

### words of pools after stage 17

What threads that free into one segment wait for, `perf` of `small-fan-out` (`perf-logs/17-pools-split-retire`): with 12 threads the line of the word of the segment takes a third of
their cycles, and almost a half of this was not the word but the range next to it, which every free reads. The freed chunk takes 2 - 8 %, the root about 1 %. The word of the segment
pool costs little by itself, but it was on the line of the header, and every free reads the header.

So the word of a segment is apart from the range and from the line of the owner, and the word of a segment pool from its header. ns per object, medians of 15 runs over 3 copies,
before / now / with 2 slots, see below:

| scenario | 1 thread (2 for the last two) | 4 threads | 12 threads |
| --- | --- | --- | --- |
| small-fan-out | - | 54.0 / 45.6 / 43.8 | 272 / 202 / 161 |
| small-exchange | - | 61.1 / 56.1 / 58.8 | 188 / 170 / 174 |
| thread-churn | 59.3 / 58.2 / 58.9 | | 277 / 277 / 282 |
| small-random | 24.9 / 24.6 / 25.6 | | 27.4 / 26.8 / 27.1 |
| small-lifo | 17.0 / 17.5 / 17.8 | | |
| small-pair | 16.9 / 16.9 / 16.9 | | |
| small-pipe | 53.6 / 52.3 / 53.5 | | 61.3 / 59.2 / 60.9 |
| small-pipe, half of the queue is free | 21.3 / 21.0 / 22.1 | | 23.4 / 22.8 / 24.2 |

`small-fan-out` with 2 threads: 33.9 / 33.4 / 34.9. `small-lifo` is really 1 - 3 % slower: 16.8 / 17.0 / 17.6 and 17.3 / 17.7 in two
other series, the reason is not known, the number of instructions is the same. Memory and the longest pause did not change.

**Retire slots**, several words for a segment. Built, works, commit "Pools: retire slots", taken out again by the next one. A slot is `{ retired, next_retired }` and takes the place of
the segment in the chain: chunk - slot - segment pool - tla. The segment is not a level then, it consists of slots, so the contract of retire-reclaim is the same.

- They help only if about ten threads free into one segment at the same time. Everything else is 2 - 5 % slower: after every reclaim there are more words to raise a flag of and to
  collect. 4 slots against 2: `small-fan-out` 140 instead of 164 with 12 threads, `small-exchange` 186 instead of 173.
- By position (halves, quarters of a segment) they do not work: 204 against 200 with one word. The chunks in circulation are at the beginning of a segment. Interleaved ones do.
- A slot chosen by the thread that frees is the fastest, 143 against 157 with 2 slots, but a chunk that is freed twice by two threads would get into two lists, and nobody would notice.
- Smaller segments are no substitute: with `segment_size_log2` 16 and 17 `small-fan-out` is the same, neighbouring objects still come from one segment. `small-random` with one thread is
  20 and 8 % slower. But `thread-churn` with 12 threads is 19 - 21 % faster, the reason is not known.
- A prefetch of the word for writing and a pair of lines of its own for the word of the segment pool: no difference.

### arenas in segments (stage 23)

An experiment, arenas in segments took the requests of pools, a switch of the build selected one of them. Since stage 24 they serve
`short_term` and the switch is gone, see below. `core/arena_segments.hpp`,
`arena/segment_arena_allocator.hpp`. A chunk of the rca is divided into segments, each is a small `FastArena` for any size and alignment. No
bins.

- The handle of an arena is exactly at the beginning of its segment: `ptr & -segment_size`. Neither handles nor first allocations are
  shifted, this is a decision of the owner. The handle of the chunk (`ArenaSegments`) is where all chunk handles are and is written only by
  the owner.
- `current` is one arena per tla and category. A request does not fit: the arena is left, nobody looks for space in it. The next one is the
  arena of the chunk that became free last, then a segment that was never used, then a new chunk.
- A full arena is in no list. There was to be a list for recycling, but nothing reads it: a free finds the arena by the pointer, a remote
  free puts it into the retired list of the tla, and the counter of freed bytes tells when it is empty.
- An empty current arena is reset in place. Another empty arena goes to the free list of its chunk. A chunk with free arenas only goes back
  to the cache of the tla, except for one, `idle`.
- An arena retires itself, not its chunk. While it is in use its chunk is not empty, so the chunk cannot be released before the owner
  reclaims it.
- An allocation takes at most a half of a segment. The middle of a segment is aligned enough for it, so an empty arena serves every allowed
  request.

Segments of 64 KiB with the same limit of 32 KiB as pools have. Peak in MiB with 64 MiB of live objects:

| segment, limit | small-replacement | moderate-replacement |
|---|---|---|
| 64 KiB, 32 KiB | 423 | 210 |
| 128 KiB, 32 KiB | 471 | 254 |
| 256 KiB, 32 KiB | 522 | 298 |

The speed is about the same: a short run, 3 repetitions, showed no size that is better everywhere.

Speed, ns per pair, medians of 5 runs, gcc, no checks. `big arenas` is the base with `[pool] max_size_log2 = 0`:

| scenario | threads | pools (stage 20) | deferred lists (stage 22) | big arenas | arenas in segments | gperftools |
|---|---|---|---|---|---|---|
| pairs of 100 bytes | 1 | 10.9 | 9.7 | 10.6 | 9.2 | 3.8 |
| small-pair | 1 | 19.4 | 18.8 | 19.1 | 17.3 | 12.9 |
| small-lifo | 1 | 18.9 | 18.4 | 17.7 | 15.9 | 12.3 |
| small-random | 1 | 27.2 | 25.3 | 31.4 | 23.2 | 16.6 |
| small-random-big-heap | 1 | 85.9 | 83.5 | 103.1 | 73.5 | 53.8 |
| moderate-random | 1 | 82.6 | 77.6 | 89.8 | 78.1 | 70.3 |
| mixed-random | 1 | 95.5 | 96.4 | 115.3 | 101.3 | 46.8 |
| small-pair | 12 | 22.3 | 21.8 | 21.8 | 19.1 | 35.3 |
| small-lifo | 12 | 20.6 | 20.3 | 20.1 | 18.2 | 41.3 |
| moderate-random | 4 | 88.8 | 87.2 | 1034 | 190.3 | 83.1 |
| mixed-random | 4 | 150.8 | 151.7 | 190.7 | 179.2 | 127.2 |
| small-random | 12 | 32.3 | 31.3 | 237.6 | 198.6 | 36.3 |
| small-exchange | 4 | 60.4 | 59.5 | 47.5 | 47.1 | 29.4 |
| small-pipe | 4 | 53.4 | 52.6 | 21.6 | 15.9 | 81.6 |

Memory, MiB, one run, peak / after trim. 9 MiB are alive at the end of `shrink`, in others the amount from the name:

| scenario | pools (stage 20) | deferred lists (stage 22) | big arenas | arenas in segments | gperftools |
|---|---|---|---|---|---|
| small-replacement, 64 | 77 / 77 | 78 / 78 | 818 / 774 | 423 / 423 | 72 / 72 |
| moderate-replacement, 64 | 80 / 80 | 81 / 81 | 530 / 444 | 210 / 210 | 77 / 77 |
| shrink, 96 | 114 / 24 | 116 / 18 | 158 / 96 | 120 / 120 | 104 / 84 |
| lifetimes, 48 | 57 / 57 | 57 / 57 | 3255 / 3255 | 3276 / 3276 | 51 / 51 |

- Faster than pools wherever the memory is in the cache anyway: fewer instructions, nothing is written into a freed object.
- `small-random` with 12 threads is 6 times slower, `moderate-random` with 4 is 2 times. Freed memory is not used again until the whole
  segment is empty, so the threads walk through much more memory than is alive, and together they do not fit into L3. Fills from the memory
  per pair: 0.55 instead of 0.04 in the first one, 4.6 instead of 0.01 in the second one. With one thread they are 0 in both. In
  `mixed-random` it is seen with one thread already, 5.1 instead of 4.3, and it is 6 - 7 % slower. Big arenas have the same, but more of it.
- One object keeps its segment. Smaller segments help if lifetimes are random, but not in `lifetimes`: a few objects that never die are in
  every segment.
- `shrink` gives nothing back: only whole chunks return, and each has survivors.
- All handles have the same offset, and 64 KiB is the size of one way of L2 here, so all of them compete for the same sets of L1 and L2. In
  `small-random-big-heap` 76 % of loads of the handle in `cuw4_free` are served by L3, the mean latency is 40 cycles, with pools 10 % and 11
  cycles. The scenario is still faster than with pools.

### short-term arenas in segments (stage 24)

`general` and `long_term` use pools (`[pool]`, segments of 256 KiB), `short_term` uses arenas in segments (`[segment_arena]`, 64 KiB), both up
to 32 KiB. The kind is in the header of the chunk, `cuw4_free` tests pools first. `[segment_arena] max_size_log2 = 0` returns `short_term` to
arenas of 2 MiB.

ns per pair, medians of 5 interleaved runs, gcc, no checks. `2 MiB` is the library of stage 20. All columns but `pools` and tcmalloc allocate
everything as `short_term`, in `small-lifetimes` only what is short-lived:

| scenario | threads | 64 KiB | 256 KiB | 2 MiB | pools | gperftools | Google |
|---|---|---|---|---|---|---|---|
| small-pair | 1 | 17.3 | 17.3 | 18.0 | 20.5 | 12.8 | 13.5 |
| small-lifo | 1 | 16.0 | 16.0 | 16.8 | 18.7 | 12.4 | 17.8 |
| small-random | 1 | 20.7 | 19.9 | 24.9 | 25.9 | 16.4 | 17.7 |
| moderate-random | 1 | 76.0 | 65.4 | 66.3 | 77.9 | 69.8 | 74.8 |
| small-request-1000 | 1 | 15.8 | 15.9 | 16.7 | 19.8 | 12.3 | 17.4 |
| small-pair | 12 | 19.2 | 19.0 | 19.8 | 22.3 | 36.7 | 20.9 |
| small-lifo | 12 | 18.7 | 18.4 | 19.9 | 21.1 | 42.3 | 93.4 |
| small-random | 12 | 217 | 211 | 212 | 30.0 | 34.2 | 49.0 |
| small-request-1000 | 12 | 17.8 | 18.2 | 19.2 | 22.0 | 42.8 | 92.1 |
| moderate-random | 4 | 196 | 689 | 1044 | 87.2 | 83.6 | 87.3 |
| small-pipe | 4 | 18.8 | 19.7 | 15.9 | 55.8 | 81.2 | 22.0 |
| small-fan-out | 4 | 31.3 | 40.2 | 44.3 | 45.5 | 109 | 28.3 |
| small-exchange | 4 | 44.6 | 44.0 | 45.4 | 60.0 | 29.1 | 27.1 |
| small-lifetimes | 1 | 19.8 | 18.2 | 21.0 | 20.4 | 13.5 | 15.0 |
| small-lifetimes | 12 | 22.3 | 21.5 | 41.4 | 23.3 | 30.1 | 36.9 |

Differences below 5 % may be the placement of code. `moderate-random` with 256 KiB and 4 threads is unstable, 304 - 760.

Peak in MiB, one run. A wrong guess is `scripts/compare/wrong_guess.cpp`: everything is `short_term`, but a part of the objects lives for a
million of allocations:

| scenario | 64 KiB | 256 KiB | 2 MiB | pools | gperftools | Google |
|---|---|---|---|---|---|---|
| 0.1 % live long | 64 | 170 | 254 | 6 | 0.3 | 2 |
| 1 % live long | 238 | 252 | 258 | 8 | 3 | 2 |
| 10 % live long | 252 | 252 | 262 | 32 | 27 | 26 |
| lifetimes, 48, right categories | 66 | 66 | 68 | 62 | 53 | 56 |

- One thread is slower than gperftools because of the path itself: 222 instructions per pair instead of 135, the caches are not the reason.
- Several threads with memory of their own are faster than both tcmalloc if objects die together or in order.
- If they die in random order, a segment is empty late. The threads walk through more memory than L3 has: in `small-random` with 12 threads
  0.27 fills from the memory per pair, with pools 0.002. In `moderate-random` with 4 threads 5.4, with arenas of 2 MiB 41.
- `small-lifetimes` with 12 threads had the same reason, 0.038 fills with arenas of 2 MiB, 0.001 with 64 KiB. Now categories cost nothing
  there.
- `small-exchange` is slower than tcmalloc because of remote frees: 26 % of the time is `deallocate_remote`, 8 % the reclaim. tcmalloc puts a
  foreign object into the cache of the thread that frees it.
- 64 KiB stay the default: 256 KiB win up to 14 % with one thread, but lose several times in `moderate-random` with 4 and hold more after a
  wrong guess.
- Pools did not become slower than in stage 20: `small-pair` 20.6 and 20.7, 21.8 and 21.7 with 12 threads, `small-random` 28.7 and 27.3, the
  ranges overlap, 30.6 and 30.5 with 12.

## alloc

### options, `alloc/options.hpp`, `alloc/config_parser.hpp`

`parse_config(std::string_view text, Handler&& handler)`: generic parser, calls `handler(ConfigEntry {section, key, value, line, error})`,
`error` is not null for a malformed line. Never aborts.
`AllocatorOptions { allocator, reclaim, rca, rca_huge { enabled, config }, pool, segment_arena, diagnostics }` takes its defaults from `conf.hpp`.
`load_options(const char* path)`, `load_options_from_environment()`. An unknown key or a bad value produces a warning with
the line number and keeps the default. `validate_options` is per section: an invalid section falls back to its defaults with a warning.
`visit_options` is the only list of keys. Limits are described in `cuw4.conf`. `size_cutoff_log2` and `max_alignment_log2` never exceed
the smallest chunk size of the enabled rcas.

| section | keys (default) |
| --- | --- |
| `[allocator]` | `heap_sharing` (private), `max_threads` (1024), `size_cutoff_log2` (14), `max_alignment_log2` (12), `cache_size_log2` (26), `max_cached_chunk_size_log2` (30, no limit) |
| `[reclaim]` | `retired_period` (256), `dead_period` (1024), `max_arenas_per_reclaim` (64) |
| `[rca]` | `region_size_log2` (36), `min_chunk_size_log2` (21), `max_chunk_size_log2` (26), `splits_log2` (4), `retain` (off), `region_cache_size_log2` (24) |
| `[rca_huge]` | `enabled` (off), `page_size_log2` (30), `region_size_log2` (36), `min_chunk_size_log2` (30), `max_chunk_size_log2` (30), `splits_log2` (0), `retain` (on) |
| `[pool]` | `max_size_log2` (15), `segment_size_log2` (18) |
| `[segment_arena]` | `max_size_log2` (15), `segment_size_log2` (16) |
| `[diagnostics]` | `alloc_shadow` (off), `chunk_shadow` (off) |

`[pool]`: the limit is the greatest power of two, half-steps are below it, so 15 is up to 32 KiB with 24 KiB as the greatest half-step. 0
turns pools off. A segment is not less than the greatest size and `max_alignment_log2`, not greater than the smallest chunk of `[rca]`, and
every chunk has a segment for every size. The section depends on two others, so its defaults may not fit them (chunks of `[rca]` less than a
segment, alignment above it). Then pools are turned off with a warning. `[segment_arena]` follows the same rules, but its limit is less than a
segment: an arena serves at most a half of it.

Environment variable: `conf_config_variable`, `CUW4_CONFIG` (read with `secure_getenv`).
`page_size_log2`: 12 regular, 21 transparent huge pages, other values hugetlb.

### tla, `alloc/thread_local_allocator.hpp`

Data and rules of ownership: the owner is whoever holds the lock, the state is a hint for everybody else.

Persistent part (survives reuse of the slot): robust lock, id, `owner` (id of the thread that uses the tla), `state` (atomic), `busy`, graveyard entry and `linked`.
Rest: retire root (always has the retired flag set) + postponed list, arena allocators, cached chunks, counters, stats.
An empty tla is valid for the next owner of the slot, so everything is created once per slot.
The handle of a cached chunk is an `UnusedChunk`: an empty header, the memory, a list entry. So any free into it aborts, and the cache does not depend on what the chunk was.

- `alloc/arena_category.hpp`: `ArenaCategory { General, ShortTerm, LongTerm, Huge }`. Each has `ArenaList small`, `StepSplitBins large` and
  `PoolAllocator pools`, `uses_pools(category)` is true for `General` and `LongTerm`.
  `ArenaType {category, kind}`, kinds are `Small`, `Large`, `Pool`, raw value = kind * num_arena_categories + category. The kind tells what the handle of a chunk is. `RcaKind {Main, Huge}`: `Huge` takes chunks from the second rca, others
  from the first one.
- `TlaState { Free, Alive, Dying, Dead, Cleaning, Corrupted }`. A zeroed slot is `Free`.
- `TlaOperationScope {tla}`: raises `busy`, resets it and calls `tsan_release(lock)` at the end. Not nested, nullptr is allowed.
- `alloc/stats.hpp`, `ThreadStats`: `operations` (count and bytes allocated, freed, freed remotely (done by this thread for others),
  reclaimed) and `memory` (chunks per category, cached chunks, postponed arenas). `operations` are reset on adoption.
  Bytes of pools are the size of the pool, not of the request: a list of retired chunks knows nothing else.

### allocator, `alloc/allocator.hpp`

`Allocator` is at the beginning of the area: options, area range, layout, limits, two rcas, slot pool, graveyard, `prev_abandoned`.
`AllocatorView::create(options, prev_abandoned)`, `destroy`. `create` validates the options. The layout of the area is computed in one
place, `allocator_layout`: allocator, metadata, tla slots, shadows, regions of rca, regions of rca_huge.
`rca(kind)`, `find_rca(ptr)`, `abandoned(ptr)`, `limits()`: cutoff, max alignment, max allocation size per category (0 if disabled),
`max_pool_size`, `allow(category, size, alignment)` tells if a request can be served at all, `batch_layout(category, count, size, alignment)` does the same for a batch
and gives its layout, `pool_size(category, size, alignment)` is empty if the request goes to arenas, `fits_pools(full_size(size, alignment))` is the same question for the hot paths. Counts greater than the maximum size are rejected first, so nothing overflows afterwards.
`AllocatorStats`: `RcaStats` of both rcas, chunks per category, cached chunks, tlas by state, abandoned frees. Everything about tlas is a
sum over the slots, there are no shared counters for it: they would become wrong if a process is killed.

### glue

- `alloc/tla_view.hpp`, `TlaMemoryView { Allocator*, ThreadLocalAllocator* }`: `allocate(category, size, alignment)`,
  `allocate_batch(category, count, size, alignment)`, `deallocate(ptr, size, alignment)`, `reclaim(max_arenas)`, `release_idle()`, `stats()`.
  - `allocate_from_pools`, `deallocate_to_pools`: hot paths of `allocate` and `deallocate`. They do nothing and tell so if the request is not usual or no segment has a free chunk.
    `find_handle`, `deallocate_own`, `deallocate_remote` are parts of `deallocate` for whoever comes from the hot path.
  - Validation: size <= max allocation, alignment is a power of two and <= max alignment. Size 0 is treated as 1. An alignment less
    than the minimum is allowed.
  - A request that `pool_size` has a size for goes to the pools of the category. If there is no chunk for them the request
    fails, it does not go to arenas: they would not get a chunk either, only an arena with free space could help.
  - Otherwise `small` is used if both size and alignment are <= cutoff.
  - Free, retire and reclaim select the code by the kind in the header: the handle is a `FastArena` or a `SegmentPool`.
  - No arena or no segment: reclaim retired memory and retry, then cached chunk, then rca. The preferred chunk size is 1/64 (`conf_chunk_share_log2`) of the memory
    owned by the category: small chunks become empty sooner, growth keeps their number logarithmic.
    If there are no chunks of the preferred size bigger ones are tried, then smaller ones that fit. If there are none at all the tla
    gives up everything idle, the other categories included, and tries once more.
  - Every rca has its own cache of chunks in the tla, a list per chunk size. Its total size is at most what the tla has in use in
    chunks of this rca, but at least `cache_size_log2`. So the system is not involved while the demand of the thread is steady, and the
    committed memory is at most twice what is owned. The limits are independent: a huge chunk neither pushes out the chunks of the main
    rca nor lets the tla keep more of them. No chunks are cached if the smallest one of the rca exceeds `cache_size_log2`, this is the
    case for the default `[rca_huge]`. A chunk greater than `max_cached_chunk_size_log2` is returned to the rca at once.
  - Batch: one request of `total_size()` goes the way of a usual allocation, the stores know nothing about it. So the whole batch selects between
    small and large arenas. Then the arena divides it and the statistics are corrected to `count` allocations. A free does not distinguish pieces.
    A batch is always in an arena, `allocate_batch` bypasses the pools: a chunk of a pool cannot be divided. The api gives only the category `general` until somebody needs more.
  - tla == nullptr on free is valid: the free is always remote then.
  - Free: `owns` of rca, then rca_huge, then the chain of `prev_abandoned` (counted no-op), otherwise abort.
- `alloc/tla_registry.hpp`, `TlaRegistryView { Allocator* }`: `acquire()`, `retire(tla)`, `cleanup()`, `cleanup_all()`,
  `maintain(tla)`.
  - The graveyard is only a hint, state and lock tell the truth. Slots of the pool are inspected one by one, by turns, and a tla in any
    state except `Free` and `Corrupted` is taken if its lock is free or its owner is dead. So a tla that the graveyard has lost because
    of a killed process is recovered. `linked` guarantees that a tla is put into the graveyard at most once, whoever takes out
    a tla that is not dead drops it.
  - acquire: dead tla from the graveyard, then dying ones, then the next slot, then a new slot. If the pool is exhausted all slots are
    inspected. A tla of a dead thread that somebody is inspecting, cleaning or adopting at this moment is waited for. Whoever claims a tla
    sets the state `Cleaning`, for a moment before that it is recognized by `holder() != owner` (ids are reused, so the state is needed).
    So acquire fails only if there are really too many living threads.
  - retire (thread guard died): release idle memory, state Dying, put into the dying list. The thread may continue to use the tla,
    it still holds the lock.
  - cleanup: promote dying tlas whose owner is dead, clean one dead tla, inspect one slot. Hints are counters in the allocator.
  - cleanup_all: cleans every dead tla without limits and waits for those that others are cleaning. The last resort before an
    allocation fails.
  - maintain: called after every operation, does reclaim and cleanup once per `retired_period` and `dead_period` operations.
  - Whoever gets a tla of a dead owner checks `busy`: 1 means Corrupted, unlock and forget.
  - Cleaning is done with the lock held and `busy` set. An empty tla goes back to the pool, otherwise to the graveyard.
  - What a killed process may lose is listed at the top of the file.

## api

`cuw4.hpp`, extern "C":

```cpp
void* cuw4_alloc(uint64_t size, uint64_t alignment);
void* cuw4_alloc_short_term(uint64_t size, uint64_t alignment);
void* cuw4_alloc_long_term(uint64_t size, uint64_t alignment);
void* cuw4_alloc_huge(uint64_t size, uint64_t alignment);   // second rca, nullptr if disabled
// general category, pieces are freed separately, nullptr if the count is 0 or the whole exceeds cuw4_max_alloc_size()
void* cuw4_alloc_batch(uint64_t count, uint64_t size, uint64_t alignment);
void  cuw4_free(void* ptr, uint64_t size, uint64_t alignment); // any of the above, nullptr is ignored

cuw4_handle cuw4_alloc_handle(uint64_t size, uint64_t alignment); // 16 bytes
void cuw4_free_handle(cuw4_handle handle);

uint64_t cuw4_min_alloc_size(), cuw4_max_alloc_size(), cuw4_min_alignment(), cuw4_max_alignment();
uint64_t cuw4_max_alloc_size_huge();                      // limit of cuw4_alloc_huge, 0 if disabled
uint64_t cuw4_huge_page_sizes(uint64_t* sizes_log2, uint64_t capacity); // returns the number of supported sizes
void cuw4_thread_stats(cuw4_thread_stats_t*); void cuw4_allocator_stats(cuw4_allocator_stats_t*);
void cuw4_reclaim(); void cuw4_cleanup();
```

The header can be compiled as C. The shared library exports only these functions (`cuw4/exports.map`) and is never unloaded (`nodelete`).

- `alloc/process.hpp`: allocator pointer and options, the lock and the pthread key are in `src/alloc/process.cpp`. `thread_state` (tla) is `thread_local constinit` with the initial-exec tls
  model (other models may call malloc for the tls block).
- The allocator is created and the config is read by the first operation. Statistics, reclaim and cleanup create nothing.
- Thread guard is a pthread key destructor, not a C++ thread_local destructor: `__cxa_thread_atexit` calls calloc. It retires the tla,
  the thread may use it afterwards. The guard is optional: without it dead tlas are found by the inspection of slots.
- `pthread_atfork`: prepare takes the lock, parent and child release it. The child resets `thread_state`. The key keeps the inherited
  value, the destructor looks only at `thread_state`.
  - private: the allocator becomes `prev_abandoned` of a new one, which is created by the first operation of the child. Options are
    inherited, the config is not read again.
  - shared: prepare creates the allocator if there is none, otherwise the parent and the child would get different heaps.
- Handlers and the key are registered by a constructor of the library. So handlers of the program run outside of ours and can allocate,
  and libc has room for them without malloc.
- Every operation is wrapped in `TlaOperationScope` and ends with `TlaRegistryView::maintain`.
- Allocation fails: if the request is allowed, `cleanup_all` is called and the allocation is repeated.
- Free without a tla: one attempt to get it, if it fails the thread frees without a tla until it allocates successfully.

Malloc inside of glibc (2.44):
- `pthread_setspecific` calls calloc for keys with index 32 and greater. If the library gets such a key there is no thread guard.
- `pthread_atfork` calls malloc for handler 49 and later. It is called once, when the library is loaded. This is the only possible malloc.
- `pthread_key_create`, `fork`, mutexes and `secure_getenv` do not call it.

## Facts checked on the target machine (Linux 7.3, glibc)

- A robust mutex reports EOWNERDEAD after death of a thread and, if shared, after death of a process.
- 400 GiB MAP_SHARED|MAP_NORESERVE is accepted. MADV_REMOVE gives the memory back and zeroes it.
- hugetlb mapping with NORESERVE succeeds with an empty pool, MADV_POPULATE_WRITE then fails with EFAULT.
- The hugetlb pool is empty (`HugePages_Total: 0`): tests that need hugetlb pages must be skipped with a message, never faked.
- Installed for comparison: libtcmalloc_minimal.so.4 (`tc_malloc`), libtbbmalloc.so.2 (`scalable_malloc`).
