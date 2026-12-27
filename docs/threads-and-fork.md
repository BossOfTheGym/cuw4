# Threads and fork

The terms are explained in [architecture](architecture.md#terms). Details are in [process.hpp](../cuw4/include/cuw4/alloc/process.hpp)
and [tla_registry.hpp](../cuw4/include/cuw4/alloc/tla_registry.hpp).

## Life of a thread

All functions can be called by any thread at any time, except from signal handlers. No registration is needed.

- **First operation.** The thread gets a tla and takes its lock. It holds the lock until its death. The number of tlas
  is limited by `max_threads`. If all of them are occupied, allocations of the thread return null pointers, but it can
  still free.
- **Exit.** A destructor of a pthread key releases the unused chunks of the tla and puts it into the list of dying ones.
  The thread can still use cuw4 in destructors that run later.
- **After death.** The lock is robust: the system reports that its owner is dead. Then anybody may take the tla. If
  nothing in it is in use, it becomes free. Otherwise it goes to the graveyard, from where it is given to a new thread
  together with its memory, or is cleaned again later.

```
    free --> alive --> dying --> dead --> free
               ^                  |
               +--- new thread ---+
```

Memory allocated by a thread stays valid after its death. Any thread can free it.

Cleaning is done by the threads that work, a little every `dead_period` operations. Before an allocation fails for lack
of memory, the thread cleans up after all dead threads without a limit, and waits for the tlas that other threads are
cleaning at this moment.

A thread that uses cuw4 may be cancelled by `pthread_cancel`: no function of cuw4 is a cancellation point. Asynchronous
cancellation (`PTHREAD_CANCEL_ASYNCHRONOUS`) is not supported.

If the program has created 32 or more pthread keys before cuw4 is loaded, there is no destructor: a key with a greater
index would make glibc call `malloc`. Dead threads are still found, but their unused memory is released later.

## Fork

`heap_sharing` in the [config](configuration.md) selects what a forked child gets.

**private**, the default. The child has a copy of the memory, as usual after a fork. It can read and write what it has
inherited. Its first allocation or free creates a new allocator. Memory allocated before the fork cannot be reused in
the child: a free of it does nothing except for incrementing `abandoned_frees` in the statistics.

**shared**. The parent and the children use one heap. A pointer is valid in all of them, any process can free memory of
any other. The child gets its own tlas. Limits such as `max_threads` are common for all processes. How to pass pointers
and how to synchronize is up to the program:

```cpp
#include <cuw4/cuw4.hpp>

#include <cstdio>

#include <sys/wait.h>
#include <unistd.h>

// run with heap_sharing = shared
int main() {
    int* value = (int*)cuw4_alloc(sizeof(int), alignof(int));
    if (!value) {
        return 1;
    }
    *value = 1;
    pid_t child = fork();
    if (child == 0) {
        *value = 2;
        _exit(0);
    }
    waitpid(child, nullptr, 0);
    std::printf("%d\n", *value);
    cuw4_free(value, sizeof(int), alignof(int));
}
```

It prints 2 with a shared heap and 1 with a private one.

Only processes connected by fork can share a heap. After `exec` the heap is gone. All of them must be in the same pid
namespace: the locks that detect the death of a thread know only thread ids.

A shared heap is not written to core dumps. To dump shared memory the system allocates every page of the range, also
those that were never used, so the crash of one process could take all memory of the machine. The same happens if the
program locks its memory by `mlockall` without `MCL_ONFAULT`, do not combine it with a shared heap.

The fork may happen while other threads allocate, cuw4 has handlers registered with `pthread_atfork`. This has
consequences:

- A child created by `vfork` or by a direct call of `clone` bypasses the handlers and must not use cuw4. `vfork`
  followed by `exec` is fine.
- Fork handlers of the program may use cuw4 only if they were registered after the library was loaded. With normal
  linking handlers registered in `main` are fine. If the library is loaded by `dlopen`, handlers registered before that
  may deadlock or use the tla of the parent.
- `pthread_atfork` of glibc calls `malloc` if there are already 48 handlers. cuw4 calls it once, when the library is
  loaded. This is the only possible `malloc`.

## Processes that end

This section is about a shared heap. The memory of a private heap disappears with its process.

When a process ends, its threads are dead for the others, and their tlas are recovered as described above. The heap
stays usable in any case. But some memory is not recovered:

- What the process has allocated stays allocated until another process frees it. cuw4 does not know that nobody needs
  it.
- If a thread was inside of a cuw4 function, its tla cannot be trusted. It is marked as corrupted and never used again.
  **All chunks of this tla are lost**, with all allocations in them and with the place in `max_threads`. Existing
  allocations in these chunks can still be used, but freeing them returns nothing. `tlas_corrupted` in the statistics
  counts such tlas.
- If the thread was cleaning up after a dead one, that tla is lost too.
- If the thread was freeing memory of another tla, this arena or this segment pool may never be reused, and an arena in a segment keeps its
  chunk. The tla itself continues to work.
- A chunk that was being taken from the rca or returned to it is lost.

A process that is stopped (`SIGSTOP`, a debugger) is not dead. If it was cleaning up after a dead thread at that
moment, other threads that are out of memory or cannot get a tla wait until it continues.

It does not matter how the process ends. Death by a signal is the obvious case, but `exit`, `_exit` or a return from
`main` while other threads are allocating has the same effect. **Join the threads that use cuw4 before a process with a
shared heap exits.** Otherwise every such process may take a few tlas with it, until there are none left.
