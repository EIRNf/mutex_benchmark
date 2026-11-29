#ifndef LAMPORT_LOCK_HPP
#define LAMPORT_LOCK_HPP

#pragma once

#include "lock.hpp"
#include "trylock.hpp"
#include "wait_policy.hpp"
#include "../utils/cxl_utils.hpp"
#include <new>
#include <stdexcept>
#include <iostream>


// Lamport's fast mutual exclusion (1987): announce in b[i], write x, check y,
// write y, check x; a contended thread waits for everyone's b[] to drop and
// re-checks y. trylock() takes the mutex only to arbitrate the `fast` flag
// (the waker lock of the *_lamport elevators and the balancer lock of the
// *_lamport network locks); lock()/unlock() are the mutex itself.
//
// Plain loads and stores with fences (LOCK_PERFORMANCE_PLAN.md, Phase 3).
// x and y used to be std::atomic with the default ordering, which made x86
// compile every store to them as xchg and silently supplied two orderings
// the algorithm needs on arm64; both are explicit now (StoreFence before x,
// ReleaseFence before y = 0 in trylock).
template <class Wait = lockwait::Spin>
class BasicLamport : public virtual TryLock {
public:
    // The waker part of an elevator's registered name (linear_lamport_elevator).
    static const char *waker_name() { return "lamport"; }

    static size_t get_cxl_region_size(size_t num_threads) {
        return sizeof(size_t) * 2 + std::hardware_destructive_interference_size * (num_threads + 1) + sizeof(bool) + 7; // padding
    }

    void init(size_t num_threads) override {
        volatile char *_cxl_region = (volatile char*)ALLOCATE(get_cxl_region_size(num_threads));
        region_init(num_threads, _cxl_region);
    }

    inline volatile bool *get_b(size_t thread_id) {
        volatile bool *result = (volatile bool*)&this->_cxl_region[thread_id * std::hardware_destructive_interference_size];
        return result;
    }

    // Whether this thread holds the mutex through lock(); in b[i]'s cache
    // line, read and written only by its own thread.
    inline volatile bool *get_held(size_t thread_id) {
        return (volatile bool*)&this->_cxl_region[thread_id * std::hardware_destructive_interference_size + 1];
    }

    void region_init(size_t num_threads, volatile char *_cxl_region) override {
        this->_cxl_region = _cxl_region;
        size_t offset = 0;
        offset += std::hardware_destructive_interference_size * (num_threads + 1);
        this->x = (volatile size_t*)&_cxl_region[offset];
        *this->x = 0;
        offset += sizeof(size_t);
        this->y = (volatile size_t*)&_cxl_region[offset];
        *this->y = 0;
        offset += sizeof(size_t);
        this->fast = (volatile bool*)&_cxl_region[offset];
        *fast = false;
        for (size_t thread_id = 0; thread_id < num_threads; ++thread_id) {
            *get_b(thread_id) = false;
            *get_held(thread_id) = false;
        }
        this->num_threads = num_threads;
    }


    void lock(size_t thread_id) override {
    start:
        volatile bool *my_b = get_b(thread_id);
        *my_b = true;  // trying to get the lock
        StoreFence();  // b[i] is visible before x: a slow-path thread that sees our x must see b[i]
        *x = thread_id + 1;  // first confirmation
        Fence();  // x is visible before we read y
        if (*y != 0) {
            *my_b = false;  // no longer trying
            {
                Wait wait;
                while (*y != 0) wait.pause();  // wait for the holder to leave
            }
            goto start;
        }
        *y = thread_id + 1;  // second confirmation
        Fence();  // y is visible before we read x
        if (*x != thread_id + 1) {  // someone else started: the slow path
            *my_b = false;
            AcquireFence();  // the x read above happens before the b[] reads below
            for (int j = 0; j < (int)num_threads; j++) {
                Wait wait;
                while (*get_b(j)) wait.pause();  // wait for contention to drop
            }
            AcquireFence();  // the b[] reads happen before the y read
            if (*y != thread_id + 1) {  // someone else won the second confirmation
                {
                    Wait wait;
                    while (*y != 0) wait.pause();  // wait for them to unlock
                }
                goto start;
            }
        }
        AcquireFence();  // the critical section starts after the read that let us in
        *get_held(thread_id) = true;
    }

    bool trylock(size_t thread_id) override {
        volatile bool *my_b = get_b(thread_id);
        *my_b = true;
        StoreFence();  // b[i] before x, as in lock()
        *x = thread_id + 1;
        Fence();  // x is visible before we read y
        if (*y != 0) {
            *my_b = false;
            return false;
        }
        *y = thread_id + 1;
        Fence();  // y is visible before we read x
        if (*x != thread_id + 1) {
            *my_b = false;
            AcquireFence();  // the x read before the b[] reads
            for (int j = 0; j < (int)num_threads; j += 1) {
                while (*get_b(j)) {}  // short doorway wait
            }
            AcquireFence();  // the b[] reads before the y read
            if (*y != thread_id + 1) {
                return false;
            }
        }
        // We hold the mutex: claim `fast` if it is free, then release the mutex.
        AcquireFence();  // the mutex is ours before we read fast
        bool leader;
        if (!*fast) {
            leader = true;
            *fast = leader;
        } else {
            leader = false;
        }
        ReleaseFence();  // fast is read and written before another thread can get the mutex
        *y = 0;
        StoreFence();  // y = 0 before b[i] = false, as in unlock()
        *my_b = false;
        return leader;
    }

    // Releases what this thread holds. After lock(): the mutex (y, then b[i]).
    // After a successful trylock(): only `fast`, since trylock() already gave
    // the mutex back; writing y = 0 then (as this did before 2026-11-23) could
    // clear another thread's hold on the mutex inside its own trylock() and let
    // a third in, so two threads could both become leader.
    void unlock(size_t thread_id) override {
        ReleaseFence();  // the critical section (or the waker's work) finishes first
        if (*get_held(thread_id)) {
            *get_held(thread_id) = false;
            *y = 0;
            StoreFence();  // y = 0 before b[i] = false (Lamport's order)
            *get_b(thread_id) = false;
            Wait::notify(y);
        }
        *fast = false;
    }

    void destroy() override {
        FREE((void*)_cxl_region, get_cxl_region_size(num_threads));
    }

    std::string name() override {
        return "lamport";
    }
private:
    volatile char *_cxl_region;
    volatile size_t *x;
    volatile size_t *y;
    volatile bool *fast;

    size_t num_threads;
};

using LamportLock = BasicLamport<>;

#endif // LAMPORT_LOCK_HPP