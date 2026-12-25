#pragma once

#include <atomic>
#include <cerrno>
#include <new>

#include <linux/futex.h>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/sanitizers.hpp"
#include "cuw4/sys/robust_lock.hpp"

namespace cuw4 {
    inline RobustLockView RobustLockView::create(Memory memory, HeapSharing sharing) {
        if (CUW4_FAILS(memory.fits<RobustLock>(), "invalid memory")) {
            return {};
        }
        auto* lock = new (memory.ptr) RobustLock{};
        int pshared = sharing == HeapSharing::Shared ? PTHREAD_PROCESS_SHARED : PTHREAD_PROCESS_PRIVATE;
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        bool created = pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) == 0
            && pthread_mutexattr_setpshared(&attr, pshared) == 0
            && pthread_mutex_init(&lock->mutex, &attr) == 0;
        pthread_mutexattr_destroy(&attr);
        return {created ? lock : nullptr};
    }

    inline RobustLockStatus RobustLockView::try_lock() {
        int result = pthread_mutex_trylock(&lock->mutex);
        if (result == EBUSY) {
            return RobustLockStatus::Busy;
        }
        CUW4_CHECK(result == 0 || result == EOWNERDEAD, "robust lock is broken");
        tsan_hide_lock(&lock->mutex);
        if (result == EOWNERDEAD) {
            CUW4_CHECK(pthread_mutex_consistent(&lock->mutex) == 0, "robust lock cannot be recovered");
            tsan_acquire(lock);
            return RobustLockStatus::OwnerDead;
        }
        return RobustLockStatus::Acquired;
    }

    inline void RobustLockView::unlock() {
        tsan_show_lock(&lock->mutex);
        CUW4_CHECK(pthread_mutex_unlock(&lock->mutex) == 0, "robust lock is released by a thread that does not own it");
    }

    // The format of the word is defined by the system: when a thread dies it looks for its id there.
    inline uint32 RobustLockView::holder() const {
        return (uint32)std::atomic_ref{lock->mutex.__data.__lock}.load(std::memory_order_acquire) & FUTEX_TID_MASK;
    }
}
