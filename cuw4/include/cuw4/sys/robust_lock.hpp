#pragma once

// Lock that tells if its owner is dead. It is held for the whole life of the owner, so there is no way to wait for it.
//
// * The owner is a thread. If the lock is created for a shared heap the owner may belong to any process that shares the memory.
//   A lock for a private heap is useless in a forked child: its owner does not exist there, so it is busy forever.
// * The memory of a held lock must stay mapped: the system keeps a list of locks held by a thread.
// * tsan does not know what a dead owner has done before its death. The owner has to call tsan_release(lock) when the protected
//   data is in a state that may be left to others.

#include <pthread.h>

#include "cuw4/base/memory.hpp"
#include "cuw4/base/typedefs.hpp"
#include "cuw4/sys/heap_sharing.hpp"

namespace cuw4 {
    enum class RobustLockStatus : uint32 {
        Acquired,  // the caller owns the lock
        OwnerDead, // the caller owns the lock, the previous owner died without releasing it. Reported once per death
        Busy,      // the owner is alive, it may be the caller itself
    };

    struct RobustLock {
        pthread_mutex_t mutex;
    };

    struct RobustLockView {
        static RobustLockView create(Memory memory, HeapSharing sharing);

        RobustLockStatus try_lock();
        // only the owner can do it
        void unlock();

        // Id of the thread that holds the lock, zero if nobody does or if the owner is dead. May be called by any thread.
        uint32 holder() const;

        explicit operator bool() const {
            return lock;
        }

        RobustLock* lock{};
    };
}

#include "cuw4/sys/robust_lock.impl.hpp"
