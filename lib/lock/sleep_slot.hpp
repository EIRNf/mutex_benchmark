#ifndef LOCK_SLEEP_SLOT_HPP
#define LOCK_SLEEP_SLOT_HPP

#include <semaphore>

// One sleeping place for a lock's waiters: sleep() blocks until a wake();
// wake() leaves at most one wake-up pending (a binary semaphore cannot hold
// two). Used by wait_spin and lamport_sleeper. Until 2026-11-29 every
// SoftwareMutex carried one in the base class, whether it slept or not.
struct SleepSlot {
    void sleep() { sem.acquire(); }
    void wake() {
        (void)sem.try_acquire();  // drop a pending wake-up so release() cannot overflow
        sem.release();
    }
    std::binary_semaphore sem{0};
};

#endif // LOCK_SLEEP_SLOT_HPP
