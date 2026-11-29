#ifndef LOCK_KNUTH_LOCK_CPP
#define LOCK_KNUTH_LOCK_CPP

#include "lock.hpp"
#include "wait_policy.hpp"
#include "../utils/cxl_utils.hpp"
#include "../utils/region_layout.hpp"
#include <stdexcept>
#include <cstring>

#define NOT_IN_CONTENTION 0
#define LOOPING 1
#define HAS_LOCK 2

// Knuth (1966): each thread announces LOOPING, scans from the turn variable
// k down for anyone ahead of it, then announces HAS_LOCK and backs off if
// anyone else did too. Bounded waiting (at most 2^(n-1) - 1 turns).
//
// Plain loads and stores with fences (LOCK_PERFORMANCE_PLAN.md, Phase 3). It
// used std::atomic with the default ordering and no explicit fence, so the
// compiler supplied every ordering (an xchg per store on x86); each one the
// algorithm needs is written out now.
template <class Wait = lockwait::Spin>
class BasicKnuth : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        RegionLayout layout;
        auto k_handle = layout.reserve<int>();
        auto control_handle = layout.reserve_array<int>(num_threads);

        _cxl_region_size = layout.total_size();
        _cxl_region = (volatile char*)ALLOCATE(_cxl_region_size);

        this->k = RegionLayout::resolve(k_handle, _cxl_region);
        this->control = RegionLayout::resolve(control_handle, _cxl_region);

        memset((void*)control, 0, sizeof(int) * num_threads);
        *this->k = 0;
        this->num_threads = num_threads;
    }

    void lock(size_t thread_id_) override {
        // j counts down to -1, so the comparison needs signed ids.
        ssize_t thread_id = thread_id_;
        Wait wait;
    beginning:
        control[thread_id] = LOOPING;
        Fence();  // LOOPING is visible before we read k and the other threads' control
    restart_loop:
        for (ssize_t j = *k; j >= 0; j--) {
            if (j == thread_id) {
                goto end_of_loop;
            }
            if (control[j] != NOT_IN_CONTENTION) {
                wait.pause();
                goto restart_loop;
            }
        }
        for (ssize_t j = num_threads - 1; j >= 0; j--) {
            if (j == thread_id) {
                goto end_of_loop;
            }
            if (control[j] != NOT_IN_CONTENTION) {
                wait.pause();
                goto restart_loop;
            }
        }
    end_of_loop:
        control[thread_id] = HAS_LOCK;
        Fence();  // HAS_LOCK is visible before we check that nobody else has it
        for (ssize_t j = num_threads - 1; j >= 0; j--) {
            if (j != thread_id && control[j] == HAS_LOCK) {
                wait.pause();
                goto beginning;
            }
        }
        *k = thread_id;
        AcquireFence();  // the critical section starts after the reads that let us in
    }

    void unlock(size_t thread_id) override {
        ReleaseFence();  // the critical section finishes before we hand on the turn
        if (thread_id == 0) {
            *k = num_threads - 1;
        } else {
            *k = thread_id - 1;
        }
        StoreFence();  // the new turn is visible before we leave contention
        control[thread_id] = NOT_IN_CONTENTION;
        Wait::notify(&control[thread_id]);
    }

    void destroy() override {
        FREE((void*)_cxl_region, _cxl_region_size);
    }

    std::string name() override {
        return "knuth";
    }

private:
    volatile char *_cxl_region;
    volatile int *control;
    volatile int *k;
    size_t num_threads;
    size_t _cxl_region_size;
};

using KnuthMutex = BasicKnuth<>;

#endif // LOCK_KNUTH_LOCK_CPP
