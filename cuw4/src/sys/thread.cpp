#include "cuw4/sys/thread.hpp"

#include <sched.h>

namespace cuw4 {
    void yield_thread() {
        sched_yield();
    }
}
