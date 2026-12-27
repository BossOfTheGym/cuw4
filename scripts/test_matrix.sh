#!/usr/bin/env bash
# Builds cuw4 in several configurations and runs the tests of each one. Compiler warnings are errors.
#
# usage: scripts/test_matrix.sh [-R <regex>] [config ...]
#   -R <regex>   run only the tests that match (ctest -R), e.g. -R test_bitmap
#   config       debug release asan tsan static nochecks clang custom, all by default
#                custom is a build with a non-standard build-time config
#
# environment:
#   BUILD_ROOT   build directories          (default: build-matrix in the repository)
#   JOBS         parallel build jobs        (default: number of cpus)
#   TEST_JOBS    parallel test jobs         (default: 1, tests start many threads themselves)

set -uo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build_root="${BUILD_ROOT:-$root/build-matrix}"
jobs="${JOBS:-$(nproc)}"
test_jobs="${TEST_JOBS:-1}"

usage() {
    sed -n '2,/^$/s/^# \{0,1\}//p' "${BASH_SOURCE[0]}"
}

# Every value differs from the standard one. CUW4_MIN_CHUNK_SIZE_LOG2 is missing: the tests need chunks of the least size.
custom_args=(
    -DCUW4_ALLOCATOR_HEAP_SHARING=shared
    -DCUW4_ALLOCATOR_MAX_THREADS=500
    -DCUW4_ALLOCATOR_SIZE_CUTOFF_LOG2=12
    -DCUW4_ALLOCATOR_MAX_ALIGNMENT_LOG2=13
    -DCUW4_ALLOCATOR_CACHE_SIZE_LOG2=25
    -DCUW4_ALLOCATOR_MAX_CACHED_CHUNK_SIZE_LOG2=24
    -DCUW4_RECLAIM_RETIRED_PERIOD=50
    -DCUW4_RECLAIM_DEAD_PERIOD=900
    -DCUW4_RECLAIM_MAX_ARENAS_PER_RECLAIM=40
    -DCUW4_RCA_REGION_SIZE_LOG2=35
    -DCUW4_RCA_MIN_CHUNK_SIZE_LOG2=20
    -DCUW4_RCA_MAX_CHUNK_SIZE_LOG2=27
    -DCUW4_RCA_SPLITS_LOG2=3
    -DCUW4_RCA_RETAIN=on
    -DCUW4_RCA_REGION_CACHE_SIZE_LOG2=23
    -DCUW4_RCA_HUGE_ENABLED=ON
    -DCUW4_RCA_HUGE_PAGE_SIZE_LOG2=21
    -DCUW4_RCA_HUGE_REGION_SIZE_LOG2=34
    -DCUW4_RCA_HUGE_MIN_CHUNK_SIZE_LOG2=22
    -DCUW4_RCA_HUGE_MAX_CHUNK_SIZE_LOG2=28
    -DCUW4_RCA_HUGE_SPLITS_LOG2=2
    -DCUW4_RCA_HUGE_RETAIN=off
    -DCUW4_POOL_MAX_SIZE_LOG2=13
    -DCUW4_POOL_SEGMENT_SIZE_LOG2=17
    -DCUW4_SEGMENT_ARENA_MAX_SIZE_LOG2=14
    -DCUW4_SEGMENT_ARENA_SEGMENT_SIZE_LOG2=15
    -DCUW4_DIAGNOSTICS_ALLOC_SHADOW=on
    -DCUW4_DIAGNOSTICS_CHUNK_SHADOW=on
    -DCUW4_CONFIG_VARIABLE=CUW4_CUSTOM_CONFIG
    -DCUW4_MAX_REGION_SIZE_LOG2=41
    -DCUW4_ARENA_LIST_PROBES=2
    -DCUW4_CHUNK_SHARE_LOG2=5
    -DCUW4_GRAVEYARD_SLOTS=12
)

config_args() {
    case "$1" in
        debug)    args=(-DCMAKE_BUILD_TYPE=Debug) ;;
        release)  args=(-DCMAKE_BUILD_TYPE=Release) ;;
        asan)     args=(-DCMAKE_BUILD_TYPE=Debug -DCUW4_ENABLE_ASAN=ON) ;;
        tsan)     args=(-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCUW4_ENABLE_TSAN=ON) ;;
        static)   args=(-DCMAKE_BUILD_TYPE=Debug -DCUW4_BUILD_SHARED=OFF) ;;
        nochecks) args=(-DCMAKE_BUILD_TYPE=Release -DCUW4_ENABLE_CHECKS=OFF) ;;
        clang)    args=(-DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++) ;;
        custom)   args=(-DCMAKE_BUILD_TYPE=Debug "${custom_args[@]}") ;;
        *)        echo "unknown config: $1" >&2; usage >&2; exit 2 ;;
    esac
}

filter=()
while getopts "R:h" option; do
    case "$option" in
        R) filter=(-R "$OPTARG") ;;
        h) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
done
shift $((OPTIND - 1))

configs=("$@")
[[ $# -eq 0 ]] && configs=(debug release asan tsan static nochecks clang custom)
for config in "${configs[@]}"; do
    config_args "$config"
done

# googletest is cloned once and shared by all configs
gtest_tag="$(sed -n '/googletest.git/,/GIT_TAG/s/^ *GIT_TAG *//p' "$root/CMakeLists.txt")"
gtest_dir="$build_root/googletest-$gtest_tag"
if [[ ! -d "$gtest_dir" ]]; then
    git -c advice.detachedHead=false clone --quiet --depth 1 --branch "$gtest_tag" \
        https://github.com/google/googletest.git "$gtest_dir" || exit 1
fi

run_config() {
    local dir="$build_root/$1"
    config_args "$1"
    cmake -S "$root" -B "$dir" "${args[@]}" -DCUW4_BUILD_TESTS=ON -DCMAKE_COMPILE_WARNING_AS_ERROR=ON \
        "-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=$gtest_dir" &&
    cmake --build "$dir" -j "$jobs" &&
    ctest --test-dir "$dir" --timeout 300 --output-on-failure --no-tests=error -j "$test_jobs" "${filter[@]}"
}

mkdir -p "$build_root"
failed=0
for config in "${configs[@]}"; do
    log="$build_root/$config.log"
    start=$SECONDS
    if run_config "$config" >"$log" 2>&1; then
        result="ok"
    else
        result="FAILED, see $log"
        failed=1
        tail -n 30 "$log"
    fi
    printf '%-10s %4ds  %s\n' "$config" $((SECONDS - start)) "$result"
done
exit $failed
