# Contract of the core

These rules hold for any allocator built from the core. The terms are explained in
[architecture](architecture.md#terms). Exact rules of every part are in its header in
[cuw4/include/cuw4/core](../cuw4/include/cuw4/core).

## Rules

**A pointer is enough to find the metadata.** Any address inside of a chunk gives the chunk handle with a few shifts
(`RegionChunkAllocatorView::locate`). `owns` tells if the address belongs to the rca, it must be checked first.

**All chunk handles have a common beginning.** `ChunkHandle`: a header and the link to the next retired
chunk. The retire word is not there: every kind of a handle has its own. So an owner has one list of retired chunks, whatever they are divided into. `ChunkHeader` contains the address of the owner and a small number, the type.
The owner is aligned to 64 bytes, its low 6 bits store the type, so there are at most 64 types. What the type means is
up to the allocator.

**The owner of a live chunk never changes.** The header is written before the first pointer into the chunk leaves the
thread. After that it is read without atomic operations. To give chunks to another thread, give it the owner as a whole.

**One thread at a time works on behalf of the owner.** It allocates, frees, reclaims and resets. Any other thread may
only retire. How the right to be the owner thread passes between threads is up to the allocator, here it is a lock in
the tla.

**An owner outlives its chunks.** The owner cannot be released while anything in its chunks is in use: another thread
may be about to retire memory to it.

**An arena must not be touched after it was retired, unless the caller was the first.** `FastArenaView::retire` returns
the previous state. If the arena was not retired yet, the caller must put it into the list of its owner. Otherwise the
owner may already have released it. Read the address of the owner before `retire`. The same is true for a segment pool and
`retire_chunk`.

**A retired amount is never zero.** The arena is retired if its word is not zero, there is no separate flag, so one
atomic addition is enough for a free by another thread. An amount of zero would leave the arena "not retired", therefore
it aborts. A list of retired arenas still needs a flag and a loop, see
[retire_reclaim.hpp](../cuw4/include/cuw4/core/retire_reclaim.hpp).

**What was passed to allocate is passed to free.** An arena does not store sizes of allocations. Without diagnostics it
only checks that the memory is inside of the used part, is aligned to 32, and that no more was freed than allocated. A
segment checks that a chunk begins at the address and that the size and the alignment lead to its size.

**Memory comes from the caller.** `create` functions get memory for the object and for everything it manages, and do not
release it. What must be committed or zeroed in advance is written in the header. There are no `destroy` functions where
there is nothing to destroy.

**Failures.** An invalid config gives a view that converts to `false`. Lack of memory gives a null pointer or an empty
chunk. An error of the program that is detected aborts.

**Handles of released chunks are cleared by the user of the rca.** The content of a new chunk and its handle is
unspecified. `TlaMemoryView` writes an empty header before it releases a chunk, this is how a free into a released chunk
is detected.

## Using a part alone

Everything below the api layer can be used without the allocator. It is header-only except for the code that calls the system, which is
in the static library `cuw4::core`. This program uses an arena alone, it is linked with
`target_link_libraries(example PRIVATE cuw4::core)`:

```cpp
#include <cuw4/core/fast_arena.hpp>

#include <cstdio>

using namespace cuw4;

int main() {
    alignas(conf_owner_alignment) static char owner[64];
    alignas(FastArena) static char handle[conf_handle_size];
    alignas(conf_min_alignment) static char memory[4096];

    FastArenaView arena = FastArenaView::create(Memory::from(handle, sizeof(handle)), {
        .owner = owner,
        .type = 0,
        .memory = memory,
        .memory_size = sizeof(memory),
    });
    if (!arena) {
        return 1;
    }
    void* ptr = arena.allocate(100, 64);
    if (!ptr) {
        return 1; // does not fit
    }
    std::printf("remaining: %llu\n", (unsigned long long)arena.remaining());
    arena.deallocate(ptr, 100);
    if (arena.resettable()) {
        arena.reset(); // everything is freed, the memory can be used again
    }
}
```

## What the allocator adds

The core does not know about tlas and categories. `TlaMemoryView` defines the owner (a tla), the types (category and kind) and the policy of
chunks. The kind tells what the chunk handle is: a `FastArena` for two kinds of arenas, a `SegmentPool` for pools, an `ArenaSegments` for
arenas in segments. Such an arena has a `FastArena` with the same type in its segment, this is what gets into the list of retired chunks. An
allocator with another kind of chunk handle has to keep `ChunkHandle` first and `next_retired` where all handles have it, fit into 192
bytes, and select the right code by the type when it frees its own memory, when it retires and when it reclaims.
