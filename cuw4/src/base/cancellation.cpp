#include "cuw4/base/cancellation.hpp"

#include <pthread.h>

namespace cuw4 {
    CancellationGuard::CancellationGuard() {
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_state);
    }

    CancellationGuard::~CancellationGuard() {
        pthread_setcancelstate(old_state, nullptr);
    }
}
