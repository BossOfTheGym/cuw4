#!/usr/bin/env bash
# Builds cuw4 in several configurations and runs the tests of each one. Compiler warnings are errors.
#
# usage: scripts/test_matrix.sh [-R <regex>] [config ...]
#   -R <regex>   run only the tests that match (ctest -R), e.g. -R test_bitmap
#   config       debug release asan tsan static nochecks clang, all by default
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

config_args() {
    case "$1" in
        debug)    args=(-DCMAKE_BUILD_TYPE=Debug) ;;
        release)  args=(-DCMAKE_BUILD_TYPE=Release) ;;
        asan)     args=(-DCMAKE_BUILD_TYPE=Debug -DCUW4_ENABLE_ASAN=ON) ;;
        tsan)     args=(-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCUW4_ENABLE_TSAN=ON) ;;
        static)   args=(-DCMAKE_BUILD_TYPE=Debug -DCUW4_BUILD_SHARED=OFF) ;;
        nochecks) args=(-DCMAKE_BUILD_TYPE=Release -DCUW4_ENABLE_CHECKS=OFF) ;;
        clang)    args=(-DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++) ;;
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
[[ $# -eq 0 ]] && configs=(debug release asan tsan static nochecks clang)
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
