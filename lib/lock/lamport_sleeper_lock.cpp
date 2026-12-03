#include "lock.hpp"
#include "sleep_slot.hpp"
#include <stdexcept>
#include <iostream>

// Lamport's fast mutex whose waits on y block on one semaphore per lock.
// 2026-12-02: the fences lamport_lock.hpp has and this copy lacked (b[i] before
// x, the slow path's reads in order, acquire, release); it lost updates on
// arm64 without them.
class LamportSleeperLock : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        this->x = (volatile size_t*)malloc(sizeof(size_t));;
        this->y = (volatile size_t*)malloc(sizeof(size_t));;
        this->b=(volatile bool*)malloc(sizeof(bool) * num_threads);
        *this->x = 0;
        *this->y = 0;
        for (size_t i = 0; i < num_threads; i++) {
            this->b[i] = false;
        }
        this->num_threads = num_threads;
    }

    void lock(size_t thread_id) override {
    start:
        b[thread_id] = true; //trying to grab the lock
        StoreFence(); // b[i] is visible before x: a slow-path thread that sees our x must see b[i]
        *x = thread_id+1; //first confirmation
        Fence();

        if (*y!=0){
            b[thread_id] = false; //no longer going for the lock
            while (*y!=0){sleeper.sleep();} //wait for whoever was trying to get it to get it
            goto start; //restart
        }

        *y = thread_id + 1; //second confirmation
        Fence();

        if (*x!=thread_id+1){ //someone started going for the lock
            b[thread_id] = false; //not longer going for the lock
            AcquireFence(); // the x read above happens before the b[] reads below
            for (int j=0; j<(int)num_threads; j++){while(b[j]){}} //wait for contention to go down
            Fence();
            if (*y!=thread_id+1){ //while waiting, someone messed with second confirmation
                while(*y!=0){sleeper.sleep();} //wait for the person to unlock
                goto start;
            }
        }
        AcquireFence(); // the critical section starts after the read that let us in
    }
    
    void unlock(size_t thread_id) override {
        ReleaseFence(); // the critical section finishes before the lock is seen free
        *y=0;
        Fence();
        b[thread_id] = false;

        sleeper.wake();
    }

    void destroy() override {
        free((void*)b);
        free((void*)x);
        free((void*)y);
    }

    std::string name() override {return "lamport_sleeper";}
private:
    volatile bool* b;
    volatile size_t *x;
    volatile size_t *y;
    SleepSlot sleeper;

    size_t num_threads;
};
