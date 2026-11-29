#include "../utils/cxl_utils.hpp"
#include "../utils/region_layout.hpp"

#include "lock.hpp"
#include "wait_policy.hpp"
#include <stdexcept>
#include "../utils/bench_utils.hpp"

#ifndef LOCK_DIJKSTRA_CPP
#define LOCK_DIJKSTRA_CPP

// Dijkstra (1965): a turn variable k, plus per-thread flags unlocking[] and
// c[]; a thread takes the turn when its holder is unlocking, then wins if no
// other thread has c[j] = false. Deadlock-free, not starvation-free.
//
// The one Dijkstra implementation (LOCK_PERFORMANCE_PLAN.md, Phase 3): "dijkstra"
// (formerly a std::atomic copy, every store an xchg on x86) and
// "dijkstra_nonatomic" both run it. Plain loads and stores with fences;
// 2026-11-23: release fence added to unlock() (lost updates on arm64 without
// it). Thread ids are 1-based inside (k = 0 means no turn).
template <class Wait = lockwait::Spin>
class BasicDijkstra : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        RegionLayout layout;
        auto k_handle         = layout.reserve<size_t>();
        auto unlocking_handle = layout.reserve_array<bool>(num_threads + 1);
        auto c_handle         = layout.reserve_array<bool>(num_threads + 1);

        this->_cxl_region_size = layout.total_size();
        this->_cxl_region = (volatile char*)ALLOCATE(_cxl_region_size);

        this->k = RegionLayout::resolve(k_handle, _cxl_region);
        *k = 0;
        this->unlocking = RegionLayout::resolve(unlocking_handle, _cxl_region);
        this->c         = RegionLayout::resolve(c_handle, _cxl_region);

        for (size_t i = 0; i < num_threads + 1; i++) {
            unlocking[i] = true;
            c[i] = true;
        }
        this->num_threads = num_threads;
    }

    void lock(size_t thread_id) override {
        const size_t me = thread_id + 1;
        unlocking[me] = false;
    try_again:
        c[me] = true;
        Fence();  // c[me] is visible before we read k
        if (*k != me) {
            {
                Wait wait;
                while (!unlocking[*k]) wait.pause();  // wait for the turn's holder to unlock
            }
            *k = me;
            Fence();  // our claim on the turn is visible before we look again
            goto try_again;
        }
        c[me] = false;
        Fence();  // c[me] = false is visible before we read everyone else's c
        for (size_t j = 1; j < num_threads + 1; j++) {
            if (j != me && !c[j]) {
                goto try_again;
            }
        }
        AcquireFence();  // the critical section starts after the reads that let us in
    }

    void unlock(size_t thread_id) override {
        const size_t me = thread_id + 1;
        ReleaseFence();  // the critical section finishes before we give up the turn
        *k = 0;
        unlocking[me] = true;
        c[me] = true;
        Wait::notify(&unlocking[me]);
    }

    void destroy() override {
        FREE((void*)this->_cxl_region, this->_cxl_region_size);
    }

    std::string name() override {
        return "dijkstra";
    }

private:
    volatile char *_cxl_region;
    size_t _cxl_region_size;
    volatile bool *unlocking;
    volatile bool *c;
    volatile size_t *k;
    size_t num_threads;
};

using DijkstraNonatomicMutex = BasicDijkstra<>;

#endif // LOCK_DIJKSTRA_CPP
