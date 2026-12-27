#pragma once

// Thread cancellation (pthread_cancel) unwinds the stack inside of some functions of libc, open, read, write and close among them.
// Nothing is ready for this here: locks would stay locked, objects half-changed. So whoever calls such a function holds a guard.

namespace cuw4 {
    // A request to cancel the thread waits until the guard is destroyed and the thread gets to the next cancellation point.
    struct CancellationGuard {
        CancellationGuard();
        ~CancellationGuard();

        CancellationGuard(const CancellationGuard&) = delete;
        CancellationGuard& operator=(const CancellationGuard&) = delete;

        int old_state{};
    };
}
