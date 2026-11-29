#ifndef LOCK_LINEAR_ELEVATOR_CPP
#define LOCK_LINEAR_ELEVATOR_CPP

#include "lock.hpp"
#include "wait_policy.hpp"
#include "spin_lock.hpp"
#include <new>
#include <stdexcept>

// Linear elevator lock. A waiter raises its is_waiting flag and spins on its
// own grant flag; the holder of a small waker lock (WakerLock::trylock) also
// watches a shared "free" flag, so the lock can be taken when nobody was seen
// waiting. unlock() scans is_waiting round-robin from the holder and grants
// the next waiter, or sets the free flag. Bounded overtaking (n - 1).
//
// One implementation for the padded and the packed layouts
// (LOCK_PERFORMANCE_PLAN.md, Phase 3): kGrantStride is the distance between
// grant flags, a cache line (linear_*_elevator) or one byte
// (linear_*_elevator_nca, to measure false sharing). The two used to be
// separate copies, and the packed one had two fences fewer. Plain loads and
// stores with fences; 2026-11-23: acquire fence at the end of lock() (both
// lost updates on arm64 without it). The waker locks order the free flag's
// reset before their own release (ReleaseFence in their unlock()).
template <class WakerLock, size_t kGrantStride, class Wait = lockwait::SpinThenYield>
class BasicLinearElevator : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        size_t waker_lock_size = WakerLock::get_cxl_region_size(num_threads);
        size_t grant_size = kGrantStride * (num_threads + 1);
        size_t is_waiting_size = sizeof(volatile bool) * num_threads;
        _cxl_region_size = grant_size + waker_lock_size + is_waiting_size;
        _cxl_region = (volatile char*)ALLOCATE(_cxl_region_size);
        if (_cxl_region == nullptr) {
            throw std::bad_alloc();
        }

        size_t offset = grant_size;
        this->designated_waker_lock.region_init(num_threads, &_cxl_region[offset]);
        offset += waker_lock_size;
        this->thread_n_is_waiting = (volatile bool*)&_cxl_region[offset];
        this->num_threads = num_threads;

        for (size_t i = 0; i < num_threads; i++) {
            *granted(i) = false;
            this->thread_n_is_waiting[i] = false;
        }
        *granted(num_threads) = true;  // the free flag: the lock starts free
    }

    void lock(size_t thread_id) override {
        volatile bool *given_lock = granted(thread_id);
        thread_n_is_waiting[thread_id] = true;
        if (designated_waker_lock.trylock(thread_id)) {
            // We are the designated waker: we also take the lock when an
            // unlocker saw nobody waiting and set the free flag.
            Fence();  // our is_waiting and the waker lock are settled before we watch the flags
            volatile bool *free_flag = granted(num_threads);
            Wait wait;
            while (*given_lock == false && *free_flag == false) {
                wait.pause();
            }
            *free_flag = false;
            designated_waker_lock.unlock(thread_id);  // its release orders the reset above
        } else {
            Wait wait;
            while (*given_lock == false) {
                wait.pause();
            }
        }
        *given_lock = false;
        AcquireFence();  // the critical section starts after the grant is seen
    }

    void unlock(size_t thread_id) override {
        // Cleared unconditionally, up front: the no-successor path below
        // previously left this thread's is_waiting flag set forever once it
        // stopped contending, so a later unlocker's scan handed the lock to
        // a thread that wasn't waiting and every real waiter deadlocked.
        thread_n_is_waiting[thread_id] = false;
        // The critical section and our is_waiting reset finish before we read
        // the others' flags and grant (both a release and write-then-read).
        Fence();
        for (size_t offset = 1; offset < num_threads; offset++) {
            size_t next = (thread_id + offset) % num_threads;
            if (thread_n_is_waiting[next]) {
                *granted(next) = true;
                Wait::notify(granted(next));
                return;
            }
        }
        *granted(num_threads) = true;  // nobody waiting: the lock is free
        Wait::notify(granted(num_threads));
    }

    void destroy() override {
        FREE((void*)_cxl_region, _cxl_region_size);
    }

    // The registered name: linear_<waker>_elevator, _nca for the packed layout.
    std::string name() override {
        return std::string("linear_") + WakerLock::waker_name() + "_elevator" + (kGrantStride == 1 ? "_nca" : "");
    }

private:
    // Grant flag of a thread; index num_threads is the free flag.
    volatile bool *granted(size_t thread_id) {
        return (volatile bool*)&_cxl_region[thread_id * kGrantStride];
    }

    volatile char *_cxl_region = nullptr;
    size_t _cxl_region_size = 0;
    size_t num_threads = 0;

    WakerLock designated_waker_lock;
    volatile bool *thread_n_is_waiting = nullptr;
};

template <class WakerLock>
using LinearElevatorMutex = BasicLinearElevator<WakerLock, std::hardware_destructive_interference_size>;

#endif // LOCK_LINEAR_ELEVATOR_CPP
