#include "lock.hpp"
#include <stdexcept>
#include "../utils/bench_utils.hpp"
#include "sleep_slot.hpp"
#include <errno.h>
#include <iostream>

#include <sys/syscall.h>

#define ULOCK_COMPARE_AND_WAIT 1
#define ULOCK_WAKE_ONE          2
#define UL_UNFAIR_LOCK          0x00000000

class DijkstraNonatomicSleeperMutex : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        this->unlocking = (volatile bool*)malloc(sizeof(bool) * (num_threads+1));
        this->c = (volatile bool*)malloc(sizeof(bool) * (num_threads+1));
        // Valid indices are 0..num_threads (num_threads+1 elements); this
        // loop previously used `<=` and wrote one element past the end of
        // both arrays on every init().
        for (size_t i = 0; i < num_threads+1; i++) {
            unlocking[i] = true;
            c[i] = true;
        }
        this->k = num_threads;
        this->num_threads = num_threads;
    }

    void lock(size_t thread_id) override {
        // TODO refactor and remove goto
        unlocking[thread_id] = false;
    try_again:
        c[thread_id] = true;
        Fence();
        if (k != thread_id) {
            while (!unlocking[k]) {
                sleeper.sleep();
            }
            k = thread_id;
            Fence();
            // goto try_again;
        } 
        c[thread_id] = false;
        Fence();
        for (size_t j = 0; j < num_threads; j++) {
            if (j != thread_id && !c[j]) {
                goto try_again;
            }
        }
        // 2026-12-02: acquire and release fences added, as in dijkstra_lock.cpp;
        // it lost updates on arm64 without them.
        AcquireFence(); // the critical section starts after the reads that let us in
    }
    void unlock(size_t thread_id) override {
        ReleaseFence(); // the critical section finishes before the lock is seen free
        unlocking[thread_id] = true;
        c[thread_id] = true;
        Fence(); //this fence might speeds thing up (makes sure they know that it is unlocked before being awoken)
        sleeper.wake();
    }
    void destroy() override {
        free((void*)unlocking);
        free((void*)c);
    }

    std::string name() override {return "dijkstra_nonatomic_sleeper";};

private:
    SleepSlot sleeper;
    volatile bool *unlocking;
    volatile bool *c;
    volatile size_t k;
    size_t num_threads;

    std::mutex waiter_lock_; //change to a basic spin lock?
};