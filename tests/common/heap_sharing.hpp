#pragma once

#include <ostream>

#include "cuw4/sys/heap_sharing.hpp"

namespace cuw4 {
    // readable names of parameterized tests
    inline void PrintTo(HeapSharing sharing, std::ostream* out) {
        *out << (sharing == HeapSharing::Private ? "private" : "shared");
    }
}
