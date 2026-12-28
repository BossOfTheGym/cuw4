#!/usr/bin/env bash
# Checks that an invalid value of the build-time config stops cmake or the compiler and that a valid one gets through.
#
# usage: check_build_config.sh <repository> <build directory> <C++ compiler>

set -uo pipefail

root="$1"
build="$2"
compiler="$3"
failed=0

# usage: build <name=value ...>, prints the output of whatever fails. The header with the options verifies the values.
build() {
    # a fresh cache every time but without the search for compilers
    cp "$build/CMakeCache.standard" "$build/CMakeCache.txt"
    cmake "$build" "${@/#/-DCUW4_}" 2>&1 >/dev/null &&
    "$compiler" -std=c++20 -fsyntax-only -I "$root/cuw4/include" -I "$build/cuw4/include" \
        -include cuw4/alloc/options.hpp -x c++ /dev/null 2>&1
}

fail() {
    echo "$1"
    failed=1
}

accepted() {
    local output
    output="$(build "$@")" || fail "$*: rejected: $output"
}

# usage: rejected <message> <name=value ...>
rejected() {
    local message="$1" output
    shift
    if output="$(build "$@")"; then
        fail "$*: accepted"
    # cmake wraps long lines
    elif [[ "$(tr -s ' \n' ' ' <<<"$output")" != *"$message"* ]]; then
        fail "$*: there is no \"$message\" in the output: $output"
    fi
}

rm -rf "$build"
cmake -S "$root" -B "$build" "-DCMAKE_CXX_COMPILER=$compiler" -DCUW4_BUILD_TESTS=OFF >/dev/null || exit 1
cp "$build/CMakeCache.txt" "$build/CMakeCache.standard"

# by cmake
rejected "must be a number" ALLOCATOR_MAX_THREADS=many
rejected "must be a number" ALLOCATOR_MAX_THREADS=-1
rejected "must be a number" ALLOCATOR_MAX_THREADS=0x10
rejected "must be a number" ALLOCATOR_MAX_THREADS=010
rejected "must be a number" ALLOCATOR_MAX_THREADS=18446744073709552640
rejected "must be a number" GRAVEYARD_SLOTS=on
rejected "must be on or off" RCA_RETAIN=1
rejected "must be on or off" RCA_HUGE_ENABLED=yes
rejected "must be on or off" DIAGNOSTICS_ALLOC_SHADOW=6
rejected "must be a word" "CONFIG_VARIABLE=MY CONFIG"
rejected "must be a word" 'ALLOCATOR_HEAP_SHARING="shared"'

# by the compiler
rejected "neither private nor shared" ALLOCATOR_HEAP_SHARING=both
rejected "defaults of [allocator]" ALLOCATOR_MAX_THREADS=0
rejected "defaults of [allocator]" ALLOCATOR_SIZE_CUTOFF_LOG2=4
rejected "defaults of [allocator]" ALLOCATOR_MAX_ALIGNMENT_LOG2=15
rejected "defaults of [allocator]" ALLOCATOR_CACHE_SIZE_LOG2=31
rejected "defaults of [allocator]" ALLOCATOR_MAX_CACHED_CHUNK_SIZE_LOG2=31
rejected "defaults of [reclaim]" RECLAIM_RETIRED_PERIOD=0
rejected "defaults of [rca]" RCA_SPLITS_LOG2=5
rejected "defaults of [rca]" RCA_REGION_SIZE_LOG2=9999999999999999999
rejected "defaults of [rca_huge]" RCA_HUGE_PAGE_SIZE_LOG2=31
rejected "defaults of [pool]" POOL_MAX_SIZE_LOG2=4
rejected "defaults of [pool]" POOL_SEGMENT_SIZE_LOG2=11
rejected "defaults of [pool]" RCA_MIN_CHUNK_SIZE_LOG2=16 RCA_MAX_CHUNK_SIZE_LOG2=21
# no room for the greatest size behind the handle of the only segment
rejected "defaults of [pool]" RCA_MIN_CHUNK_SIZE_LOG2=18 RCA_MAX_CHUNK_SIZE_LOG2=21
rejected "defaults of [segment_arena]" SEGMENT_ARENA_MAX_SIZE_LOG2=4
rejected "defaults of [segment_arena]" SEGMENT_ARENA_MAX_SIZE_LOG2=16
rejected "defaults of [segment_arena]" SEGMENT_ARENA_SEGMENT_SIZE_LOG2=11
rejected "defaults of [segment_arena]" RCA_MIN_CHUNK_SIZE_LOG2=15 RCA_MAX_CHUNK_SIZE_LOG2=21 POOL_MAX_SIZE_LOG2=0
rejected "CUW4_MIN_CHUNK_SIZE_LOG2 is less than 14" MIN_CHUNK_SIZE_LOG2=13
rejected "CUW4_MIN_CHUNK_SIZE_LOG2 is greater than 30" MIN_CHUNK_SIZE_LOG2=31
rejected "defaults of [rca]" MIN_CHUNK_SIZE_LOG2=22
rejected "CUW4_MAX_REGION_SIZE_LOG2 is greater than 42" MAX_REGION_SIZE_LOG2=43
rejected "CUW4_MAX_REGION_SIZE_LOG2 is greater than 42" MAX_REGION_SIZE_LOG2=64
rejected "CUW4_ARENA_LIST_PROBES is zero" ARENA_LIST_PROBES=0
rejected "CUW4_CHUNK_SHARE_LOG2 is greater than 63" CHUNK_SHARE_LOG2=64
rejected "CUW4_GRAVEYARD_SLOTS is not in" GRAVEYARD_SLOTS=0
rejected "CUW4_GRAVEYARD_SLOTS is not in" GRAVEYARD_SLOTS=4294967297

# the defaults of [allocator] may be greater if the least chunk is greater too
accepted MIN_CHUNK_SIZE_LOG2=16 ALLOCATOR_SIZE_CUTOFF_LOG2=16 ALLOCATOR_MAX_ALIGNMENT_LOG2=16
# the defaults of [pool] depend on the ones of [rca]
accepted RCA_MIN_CHUNK_SIZE_LOG2=19 RCA_MAX_CHUNK_SIZE_LOG2=21
accepted RCA_MIN_CHUNK_SIZE_LOG2=16 RCA_MAX_CHUNK_SIZE_LOG2=21 POOL_MAX_SIZE_LOG2=15 POOL_SEGMENT_SIZE_LOG2=16
accepted RCA_MIN_CHUNK_SIZE_LOG2=15 RCA_MAX_CHUNK_SIZE_LOG2=21 POOL_MAX_SIZE_LOG2=0 SEGMENT_ARENA_MAX_SIZE_LOG2=0
accepted RCA_MIN_CHUNK_SIZE_LOG2=16 RCA_MAX_CHUNK_SIZE_LOG2=21 POOL_MAX_SIZE_LOG2=0
# an empty value is the standard one
accepted ALLOCATOR_MAX_THREADS=
diff "$root/cuw4.conf" "$build/cuw4/cuw4.conf" || fail "the installed config is not the standard one"

exit $failed
