#!/usr/bin/env bash
# Checks dynamic symbols of the shared library: it exports exactly the functions declared in the public header and does not import
# functions that allocate memory.
#
# usage: check_exports.sh <libcuw4.so> <cuw4.hpp>

set -euo pipefail

exported="$(nm -D --defined-only "$1" | awk '{print $NF}' | sort)"
declared="$(sed -n 's/^CUW4_API .*\(cuw4_[a-z_]*\)(.*/\1/p' "$2" | sort)"
if [[ -z "$declared" || "$exported" != "$declared" ]]; then
    echo "exported symbols differ from the public functions:"
    diff <(echo "$declared") <(echo "$exported")
    exit 1
fi

# __tls_get_addr allocates memory of thread local variables
forbidden='^(malloc|calloc|realloc|reallocarray|free|memalign|aligned_alloc|posix_memalign|strdup|_Zn[wa].*|_Zd[la].*|__cxa_thread_atexit.*|__tls_get_addr)$'
if nm -D --undefined-only "$1" | awk '{sub(/@.*/, "", $NF); print $NF}' | grep -E "$forbidden"; then
    echo "these functions must not be used"
    exit 1
fi
