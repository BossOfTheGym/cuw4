#pragma once

namespace cuw4 {
    // Called between attempts of a CAS loop.
    struct SimpleBackoff {
        void operator()() const {
            __builtin_ia32_pause();
        }
    };
}
