#pragma once

// Life of tlas: how they are given to threads and what happens to them after the death of a thread.
//
//     pool --acquire--> Alive --retire--> Dying --thread is dead--> Dead --cleanup--> Free, back to the pool
//                         ^                                          | ^
//                         +---------------- acquire -----------------+ +-- cleanup, if something is still in use
//
// The truth about a tla is its state and its lock. Whoever takes the lock of a tla that is not Free becomes its owner: the previous
// one is dead or has given it up. There are two ways to find such tlas:
// * the graveyard (see graveyard.hpp) keeps those that were retired and those that are dead. This is the fast way;
// * slots of the pool are inspected one by one, by turns. This finds everything else: the thread died without calling retire, or
//   the process ended suddenly and the graveyard has lost some of its elements.
//
// So the graveyard is only a hint. Both ways may lead to the same tla, therefore:
// * `linked` of a tla is raised by whoever puts it into the graveyard and reset by whoever takes it out. If it is already raised
//   the tla is not put again: it will be taken out later, or it is lost there and will be found by the inspection of slots;
// * a tla taken out of the graveyard may be in any state, even free or used by another thread. It is just dropped then;
// * a dead tla is put into the graveyard after its state is changed and its lock is released. So if it is still linked at this
//   moment, whoever takes it out later finds it in the new state and unlocked;
// * a dying tla is put there while its owner is alive and holds the lock. Whoever takes it out too early puts it back.
//
// If `busy` is raised in a tla whose owner is dead, the owner died in the middle of an operation. The tla becomes corrupted forever.
//
// Threads: retire and maintain are called by the owner of the tla, everything else by any thread.
//
// A process may end at any point of the work of its threads: it is killed, or one thread calls exit while the others are inside of the
// allocator. The system stops those at an arbitrary instruction in both cases. What is lost in a shared heap, per thread:
// * tlas it was operating on: at most its own one and the dead one it was cleaning. They are corrupted together with their
//   chunks. See tla_view.hpp for the operations with the memory of others;
// * a slot of the pool if the thread was inside of acquire or cleanup, between the pool and one of the states. It owns no chunks.
// Everything else is recovered. Tlas that the graveyard has lost remain linked and are found only by the inspection of slots, it
// takes at most as many cleanups as there are slots.
//
// A tla of a dead thread may be out of reach because another thread is inspecting, cleaning or adopting it right now. When such tlas are
// the last hope, acquire and cleanup_all wait for them. This is safe: a thread waits for nothing while it holds a lock of a tla that is
// not its own. The state and `owner` tell whether the lock is held by the thread that uses the tla or by such a visitor.
//
// A stopped process is not a dead one. If it is stopped while it works with a tla of a dead thread or with a slot that has just become
// free, those who need this slot wait until the process continues.
//
// All processes must be in one pid namespace. Robust locks identify their owners by thread ids, equal ids in different namespaces belong
// to different threads.

#include "cuw4/alloc/allocator.hpp"
#include "cuw4/alloc/tla_view.hpp"

namespace cuw4 {
    struct TlaRegistryView {
        // Gives a tla to the calling thread: a dead one if possible, it may own some memory, otherwise a new one.
        // nullptr if all slots are occupied by living threads and corrupted tlas, or if there is no memory for a new one.
        [[nodiscard]] ThreadLocalAllocator* acquire();

        // The thread is about to die. Releases everything that is not in use, the thread may still use the tla until its death.
        // May be repeated, must be called outside of TlaOperationScope.
        void retire(ThreadLocalAllocator* tla);

        // Cleans up after dead threads. The work is limited: inspects dying tlas, cleans one dead tla and checks one slot.
        void cleanup();

        // Cleans up after all dead threads without any limits. Everything they do not use is in the rca when this returns.
        void cleanup_all();

        // Must be called after every operation of the thread, within the same scope. Does reclaim and cleanup from time to time.
        void maintain(ThreadLocalAllocator* tla);

        explicit operator bool() const {
            return allocator;
        }

        // static for the same reason as TlaMemoryView::allocate_slow_
        static void reclaim_periodically_(TlaMemoryView view);
        static void cleanup_periodically_(TlaMemoryView view);

        ThreadLocalAllocator* create_tla_();
        ThreadLocalAllocator* search_all_slots_();
        void start_life_(ThreadLocalAllocator* tla);

        // On success the caller owns the lock of the tla, its state is Cleaning. Free and corrupted tlas are not claimed.
        bool claim_(ThreadLocalAllocator* tla);
        // same for a tla that has just been taken out of the graveyard
        bool claim_unlinked_(ThreadLocalAllocator* tla);
        ThreadLocalAllocator* claim_dead_(uint32 hint);
        ThreadLocalAllocator* claim_next_slot_();
        // The tla cannot be claimed now, but its owner is dead or it is on its way to the pool or to a new owner.
        static bool in_transition_(ThreadLocalAllocator* tla);

        // The caller owns the lock, these functions release it.
        void clean_(ThreadLocalAllocator* tla, uint64 max_arenas);
        void bury_(ThreadLocalAllocator* tla);

        void promote_dying_();
        void link_dying_(ThreadLocalAllocator* tla);
        void link_dead_(ThreadLocalAllocator* tla);

        Allocator* allocator{};
    };
}

#include "cuw4/alloc/tla_registry.impl.hpp"
