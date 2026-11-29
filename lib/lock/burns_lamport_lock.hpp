#ifndef LOCK_BURNSLAMPORTLOCK_HPP
#define LOCK_BURNSLAMPORTLOCK_HPP

#pragma once

#include "lock.hpp"
#include "trylock.hpp"
#include "wait_policy.hpp"
#include "../utils/region_layout.hpp"
#include <atomic>
#include <time.h>
#include <stdexcept>
#include <string.h>

// Burns and Lamport's one-bit mutual exclusion with a "fast" flag: threads
// announce themselves in in_contention[], defer to lower ids, wait out higher
// ids, and the survivor of that doorway takes `fast` if it is free.
// Plain loads and stores with fences (LOCK_PERFORMANCE_PLAN.md, Phase 3):
// no atomic read-modify-write. Wait is how lock() waits between attempts.
// Also the waker lock of the *_bl elevators and of the counting-network
// locks, and the balancer lock of the *_bl network locks.
template <class Wait = lockwait::Spin>
class BasicBurnsLamport : public virtual TryLock {
public:
    void init(size_t num_threads) override {
        _cxl_region_size = get_cxl_region_size(num_threads);
        _cxl_region = (volatile char*)ALLOCATE(_cxl_region_size);
        this->region_init(num_threads, _cxl_region);
    }

    // The waker part of an elevator's registered name (linear_bl_elevator).
    static const char *waker_name() { return "bl"; }

    static size_t get_cxl_region_size(size_t num_threads) {
        return compute_layout(num_threads).total_size;
    }

    void region_init(size_t num_threads, volatile char *_cxl_region_in) override {
        Layout layout = compute_layout(num_threads);
        this->_cxl_region = _cxl_region_in;
        this->_cxl_region_size = layout.total_size;

        this->fast = RegionLayout::resolve(layout.fast, _cxl_region_in);
        *this->fast = false;
        this->in_contention = RegionLayout::resolve(layout.in_contention, _cxl_region_in);
        memset((void*)in_contention, 0, sizeof(bool) * num_threads);
        this->num_threads = num_threads;
    }

    bool trylock(size_t thread_id) override {
        in_contention[thread_id] = true;
        Fence();  // our flag is visible before we read anyone else's
        for (size_t higher_priority_thread = 0; higher_priority_thread < thread_id; higher_priority_thread += 1) {
            if (in_contention[higher_priority_thread]) {
                in_contention[thread_id] = false;
                return false;
            }
        }
        for (size_t lower_priority_thread = thread_id + 1; lower_priority_thread < num_threads; lower_priority_thread += 1) {
            while (in_contention[lower_priority_thread]) {
                // Busy wait for lower-priority thread to give up.
            }
        }
        // The doorway's reads finish before we read `fast`: otherwise (arm64)
        // two threads can both read fast == false and both become leader.
        AcquireFence();
        bool leader;
        if (!*fast) {
            *fast = true;
            leader = true;
        } else {
            leader = false;
        }
        // Reading and setting `fast` finish before the doorway reopens, and
        // before the leader's critical section (dmb ish on arm64 orders both;
        // x86 keeps both orders by itself).
        ReleaseFence();
        in_contention[thread_id] = false;
        return leader;
    }

    void lock(size_t thread_id) override {
        Wait wait;
        while (!trylock(thread_id)) {
            wait.pause();
        }
    }

    void unlock(size_t thread_id) override {
        (void)thread_id;
        ReleaseFence();  // the critical section finishes before the lock is free
        *fast = false;
        Wait::notify(fast);
    }

    void destroy() override {
        FREE((void*)_cxl_region, _cxl_region_size);
    }

    std::string name() override {
        return "burns_lamport";
    }

private:
    struct Layout {
        RegionLayout::Handle<bool> fast;
        RegionLayout::Handle<bool> in_contention;
        size_t total_size;
    };

    // Single source of truth for this lock's region layout -- both
    // get_cxl_region_size() and region_init() build the same layout here,
    // so the size passed to ALLOCATE/FREE can never drift from the offsets
    // actually used to place `fast`/`in_contention`.
    static Layout compute_layout(size_t num_threads) {
        RegionLayout builder;
        auto fast_handle = builder.reserve<bool>();
        auto in_contention_handle = builder.reserve_array<bool>(num_threads);
        return Layout{fast_handle, in_contention_handle, builder.total_size()};
    }

    volatile char *_cxl_region;
    size_t _cxl_region_size;
    volatile bool *fast;
    volatile bool *in_contention;
    size_t num_threads;
};

using BurnsLamportMutex = BasicBurnsLamport<>;

#endif // LOCK_BURNSLAMPORTLOCK_HPP
