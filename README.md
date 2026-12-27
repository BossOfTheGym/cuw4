# cuw4

cuw4 is a framework for building memory allocators in C++20, and a general purpose allocator built with it.

- The **core** is a set of parts, mostly header-only: a source of big blocks of memory, a bump allocator over such a block, pools of
  equal objects, a lock-free way to return memory to the thread that owns it, atomic lists. Each part has a written
  contract and can be used alone.
- The **allocator** is glue code over the core with a small C interface. It is thread-safe, never calls `malloc`, and
  can share its heap between a process and its forked children.

It is not a replacement for `malloc`: the size and the alignment of an allocation must be passed again when it is freed.

cuw4 is a rewrite of an earlier project, cuw3.

## Requirements

- Linux, x86-64, 64-bit programs only.
- CMake 3.24 or newer, a compiler and a standard library with C++20. Checked with gcc 16.2, clang 23.1 and glibc 2.44.
- The tests download googletest, so the first build with tests needs network access and git.

## Build and install

```sh
cmake -B build -DCUW4_BUILD_TESTS=OFF
cmake --build build
cmake --install build --prefix /path/to/prefix
```

| option | default | meaning |
| --- | --- | --- |
| `CUW4_BUILD_SHARED` | `ON` | shared or static library |
| `CUW4_BUILD_TESTS` | `ON` if cuw4 is the top-level project | build the tests |
| `CUW4_BUILD_BENCHMARKS` | `OFF` | build `benchmarks/` |
| `CUW4_ENABLE_CHECKS` | `ON` | additional checks, see [diagnostics](docs/diagnostics.md) |
| `CUW4_ENABLE_ASAN`, `CUW4_ENABLE_TSAN` | `OFF` | build everything with a sanitizer |
| `CUW4_<SECTION>_<KEY>` | [cuw4.conf](cuw4.conf) | defaults of the config, see [configuration](docs/configuration.md#build-time-config) |

The build type is `Release` unless `CMAKE_BUILD_TYPE` says otherwise.

To run the tests:

```sh
cmake -B build
cmake --build build
ctest --test-dir build
```

`scripts/test_matrix.sh` builds and tests several configurations, sanitizers and other defaults included. `scripts/test_matrix.sh -h`
prints its options.

## Example

`CMakeLists.txt`:

```cmake
cmake_minimum_required(VERSION 3.24)
project(example LANGUAGES C CXX)

find_package(cuw4 0.1 REQUIRED)

add_executable(example example.cpp)
target_link_libraries(example PRIVATE cuw4::cuw4)
add_executable(example_c example.c)
target_link_libraries(example_c PRIVATE cuw4::cuw4)
```

If the prefix is not a standard one, configure with `-DCMAKE_PREFIX_PATH=/path/to/prefix`. Instead of `find_package` the
repository can be added with `add_subdirectory`, the name of the target is the same. If cuw4 is a static library, the
project must enable `CXX` even if its own code is only C.

`example.cpp`:

```cpp
#include <cuw4/cuw4.hpp>

#include <cstdio>
#include <new>

struct Point {
    double x, y;
};

int main() {
    // allocate and free with the same size and alignment
    void* memory = cuw4_alloc(sizeof(Point), alignof(Point));
    if (!memory) {
        return 1;
    }
    auto* point = new (memory) Point{1, 2};
    std::printf("%g %g\n", point->x, point->y);
    point->~Point();
    cuw4_free(point, sizeof(Point), alignof(Point));

    // a handle remembers the size and the alignment
    cuw4_handle handle = cuw4_alloc_handle(1000, 64);
    cuw4_free_handle(handle);
}
```

`example.c`:

```c
#include <cuw4/cuw4.hpp>

#include <stdio.h>
#include <string.h>

int main(void) {
    char* text = cuw4_alloc(100, 16);
    if (!text) {
        return 1;
    }
    strcpy(text, "hello");
    puts(text);
    cuw4_free(text, 100, 16);
    return 0;
}
```

The public header [cuw4.hpp](cuw4/include/cuw4/cuw4.hpp) is valid C in spite of its name. It describes every function.
Besides `cuw4_alloc` there are:

- `cuw4_alloc_short_term`, `cuw4_alloc_long_term`: the same allocator, but the memory is kept apart from everything
  else. One allocation that lives long can hold a block of several megabytes, so it helps to separate such
  allocations from temporary ones.
- `cuw4_alloc_huge`: takes memory from an additional source that can use huge pages. It is off by default, see
  [configuration](docs/configuration.md).
- `cuw4_alloc_batch`: several equal allocations next to each other in one operation. Each of them is freed separately by
  `cuw4_free`, in any order and by any thread.
- `cuw4_alloc_handle`: the pointer with its size and alignment in 16 bytes. It exists only for the general category,
  that is for what `cuw4_alloc` returns.

## Documentation

- [Architecture](docs/architecture.md): terms, layers, what happens on allocation and on free.
- [Contract of the core](docs/core-contract.md): the rules that an allocator built from the core must obey.
- [Memory layout](docs/memory-layout.md): where everything is and how it is found by a pointer.
- [Threads and fork](docs/threads-and-fork.md): death of threads, private and shared heaps, killed processes.
- [Configuration](docs/configuration.md): the config file, defaults and constants of the build.
- [Diagnostics](docs/diagnostics.md): detection of errors, statistics, sanitizers.
- [Benchmarks](docs/benchmarks.md): comparison with glibc, tcmalloc, tbbmalloc and cuw3, where cuw4 loses, choice of a config.
- [Profile](docs/profile.md): where the time of the benchmarks goes, measured with `perf`.
- [How the profiles are taken](docs/perf-protocol.md): commands, what to look at and what follows from it.
- [How to add an arena allocator](docs/adding-an-arena-allocator.md): a guide with complete code.

Details are in the comments at the top of the headers, the documents link to them. The code of the
benchmarks is in `benchmarks/`.

## Limitations

- **Platform.** Linux on x86-64 only.
- **Free needs the size and the alignment** that were passed to allocate. A wrong size is not always detected and may
  corrupt memory. There is no `realloc` and no interface of `malloc`.
- **Size of an allocation** is limited by the greatest chunk: 64 MiB by default, 1 GiB at most. Alignment is limited by
  4096 by default. A request beyond the limits returns a null pointer, there is no fallback to `mmap`.
- **Address space.** About 384 GiB are reserved with the default config. If this is not allowed (`ulimit -v`), every
  allocation fails. A shared heap also needs `vm.overcommit_memory` other than 2, or enough memory for the whole range.
  `region_size_log2` reduces the reservation.
- **`mlockall`.** With `MCL_FUTURE` the reserved range counts against `RLIMIT_MEMLOCK`, so the first allocation may
  fail. Locked memory is not returned to the system. A shared heap is locked as a whole, with all its unused memory,
  unless `MCL_ONFAULT` is set.
- **Much more memory is held than is in use** if objects bigger than 32 KiB die in random order: one live object holds its whole
  chunk, and the program does not scale to many threads. Smaller ones are in pools, which reuse the memory of every single object, except for
  short-term allocations and batches. See the numbers in [benchmarks](docs/benchmarks.md).
- **Memory comes back only when threads work.** A thread keeps free chunks for itself, up to 64 MiB by default or as
  much as it has in use if this is more, and also the empty arenas it allocates from. What other threads free for it is
  taken back only by its own operations, so a thread that sleeps holds this memory. `cuw4_reclaim` releases all of it,
  it must be called by the thread itself.
- **Number of threads** that use the allocator at the same time is limited, 1024 by default. Other threads get null
  pointers.
- **Shared heap and processes that end.** What a dead process has allocated stays allocated until somebody frees it. If
  a process ends while one of its threads is inside of cuw4, all chunks of this thread are lost. This is not only about
  `SIGKILL`: a normal `exit` with other threads still running does the same. See [threads and
  fork](docs/threads-and-fork.md#processes-that-end).
- **`vfork` and `clone`.** A child created without the fork handlers of libc must not use cuw4. `vfork` followed by
  `exec` is fine.
- **`dlopen`.** If the library is loaded with `dlopen`, fork handlers that the program has registered before that must
  not use cuw4. The library is never unloaded.
- **Malloc.** cuw4 does not call `malloc`, with one possible exception: `pthread_atfork` of glibc allocates if 48
  handlers are already registered. It is called once, when the library is loaded.
- **AddressSanitizer** gives false reports if memory is passed between processes that share a heap.
- **Explicit huge pages (hugetlb)** were never tested with a real pool of free pages. Only the behaviour with an empty
  pool was checked.
- **Signals.** Nothing is async-signal-safe.

## License

MIT, see [LICENSE.md](LICENSE.md).
