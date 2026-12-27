#include "cuw4/sys/robust_lock.hpp"

#include <atomic>
#include <cerrno>
#include <new>

#include <linux/futex.h>
#include <pthread.h>

#include "cuw4/base/assert.hpp"
#include "cuw4/base/sanitizers.hpp"

namespace cuw4 {
    namespace {
        static_assert(sizeof(RobustLock) == sizeof(pthread_mutex_t) && alignof(RobustLock) == alignof(pthread_mutex_t));

        pthread_mutex_t* mutex_of(RobustLock* lock) {
            return (pthread_mutex_t*)lock->mutex;
        }
    }

    RobustLockView RobustLockView::create(Memory memory, HeapSharing sharing) {
        if (CUW4_FAILS(memory.fits<RobustLock>(), "invalid memory")) {
            return {};
        }
        auto* lock = new (memory.ptr) RobustLock{};
        int pshared = sharing == HeapSharing::Shared ? PTHREAD_PROCESS_SHARED : PTHREAD_PROCESS_PRIVATE;
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        bool created = pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) == 0
            && pthread_mutexattr_setpshared(&attr, pshared) == 0
            && pthread_mutex_init(mutex_of(lock), &attr) == 0;
        pthread_mutexattr_destroy(&attr);
        return {created ? lock : nullptr};
    }

    RobustLockStatus RobustLockView::try_lock() {
        int result = pthread_mutex_trylock(mutex_of(lock));
        if (result == EBUSY) {
            return RobustLockStatus::Busy;
        }
        CUW4_CHECK(result == 0 || result == EOWNERDEAD, "robust lock is broken");
        tsan_hide_lock(mutex_of(lock));
        if (result == EOWNERDEAD) {
            CUW4_CHECK(pthread_mutex_consistent(mutex_of(lock)) == 0, "robust lock cannot be recovered");
            tsan_acquire(lock);
            return RobustLockStatus::OwnerDead;
        }
        return RobustLockStatus::Acquired;
    }

    void RobustLockView::unlock() {
        tsan_show_lock(mutex_of(lock));
        CUW4_CHECK(pthread_mutex_unlock(mutex_of(lock)) == 0, "robust lock is released by a thread that does not own it");
    }

    // The format of the word is defined by the system: when a thread dies it looks for its id there.
    uint32 RobustLockView::holder() const {
        return (uint32)std::atomic_ref{mutex_of(lock)->__data.__lock}.load(std::memory_order_acquire) & FUTEX_TID_MASK;
    }
}
