#include "../utils/cxl_utils.hpp"

#include "lock.hpp"
#include "wait_policy.hpp"
#include <stdexcept>
#include <cstring>
#include <new>

// A bakery variant: a waiter re-reads a rival's number and stops waiting as
// soon as it changes; a thread that drew number 1 checks only lower ids.
// Plain loads and stores with fences (LOCK_PERFORMANCE_PLAN.md, Phase 3);
// 2026-11-23: release fence added to unlock() (it lost updates on arm64
// without one), an acquire between a rival's choosing and number reads, and
// 64-bit numbers (an int overflows after ~2^31 acquisitions of sustained
// contention).
template <class Wait = lockwait::Spin>
class BasicBoulangerie : public virtual SoftwareMutex {
public:
    struct ThreadData {
        volatile size_t number;
        volatile bool choosing;
    };

    void init(size_t num_threads) override {
        _cxl_region_size = std::hardware_destructive_interference_size * num_threads;
        this->_cxl_region = (volatile char*)ALLOCATE(_cxl_region_size);
        this->num_threads = num_threads;
        memset((void*)this->_cxl_region, 0, _cxl_region_size);
    }

    inline ThreadData *get(size_t thread_id) {
        return (ThreadData*)&this->_cxl_region[thread_id * std::hardware_destructive_interference_size];
    }

    void lock(size_t thread_id) override {
        ThreadData *td = get(thread_id);

        td->choosing = 1;
        Fence();  // choosing is visible before we read the numbers
        size_t max_number = 0;
        ThreadData *other_thread;
        for (size_t i = 0; i < num_threads; ++i) {
            other_thread = get(i);
            if (other_thread->number > max_number) {
                max_number = other_thread->number;
            }
        }
        td->number = max_number + 1;
        StoreFence();  // our number is visible before choosing = 0
        td->choosing = 0;
        Fence();  // our number is visible before we read anyone else's
        
        //limit the number of thread to check
        size_t limit;
        if (td->number == 1 && thread_id > 0) {
            limit = thread_id;
        }
        else {
            limit = num_threads;
        }

        size_t prev_j, curr_j;
        for (size_t j = 0; j < limit; ++j) {
            other_thread = get(j);
            if (j == thread_id) {
                continue;
            }
            {
                Wait wait;
                while (other_thread->choosing) wait.pause();  // wait until they have chosen
            }
            AcquireFence();  // read their number only after they finished choosing it
            prev_j = other_thread->number;
            curr_j = other_thread->number;
            Wait wait;
            while (curr_j != 0 && (curr_j < td->number || (curr_j == td->number && j < thread_id)) && curr_j == prev_j) {
                wait.pause();
                prev_j = curr_j;
                curr_j = other_thread->number;
            }
        }
        AcquireFence();  // the critical section starts after the reads that let us in
    }

    void unlock(size_t thread_id) override {
        ReleaseFence();  // the critical section finishes before we leave
        get(thread_id)->number = 0;
        Wait::notify(&get(thread_id)->number);
    }

    void destroy() override {
        FREE((void*)this->_cxl_region, _cxl_region_size);
    }
    
    std::string name() override { 
        return "boulangerie"; 
    }

private:
    volatile char *_cxl_region;
    size_t num_threads;
    size_t _cxl_region_size;
};

using Boulangerie = BasicBoulangerie<>;
