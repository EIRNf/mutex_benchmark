#ifndef LOCK_BAKERY_MUTEX_CPP
#define LOCK_BAKERY_MUTEX_CPP

#include "../utils/cxl_utils.hpp"
#include "lock.hpp"
#include "wait_policy.hpp"
#include <cstring>
#include <new>
#include <stdexcept>

// Lamport's bakery: take a number above everyone's, then wait for every
// thread with a smaller (number, id). First come, first served after the
// doorway.
//
// The one bakery implementation (LOCK_PERFORMANCE_PLAN.md, Phase 3). It
// replaces three copies that ordered their accesses differently: a
// std::atomic version (x86 compiled every store as xchg), a volatile one
// without a release fence in unlock() (lost updates on arm64), and the
// counting-network balancer's own copy. Plain loads and stores with fences;
// each thread's entry has its own cache line in one ALLOCATE region, so
// `placement = locks` can put it in CXL memory.
//
// Numbers grow while the bakery is never empty; 64 bits do not overflow in
// practice (the old volatile copy used int).
template <class Wait = lockwait::Spin>
class BasicBakery : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        _cxl_region_size = kLine * num_threads;
        _cxl_region = (volatile char*)ALLOCATE(_cxl_region_size);
        if (_cxl_region == nullptr) {
            throw std::bad_alloc();
        }
        memset((void*)_cxl_region, 0, _cxl_region_size);
        this->num_threads = num_threads;
    }

    void lock(size_t thread_id) override {
        Entry *me = get(thread_id);
        // Doorway: choose a number above everyone's.
        me->choosing = true;
        Fence();  // choosing is visible before we read the numbers
        size_t max_number = 0;
        for (size_t j = 0; j < num_threads; j++) {
            size_t number = get(j)->number;
            if (number > max_number) {
                max_number = number;
            }
        }
        const size_t mine = max_number + 1;
        me->number = mine;
        StoreFence();  // our number is visible before choosing = false
        me->choosing = false;
        Fence();  // our number is visible before we read anyone else's

        // Wait for every thread with a smaller (number, id).
        for (size_t j = 0; j < num_threads; j++) {
            if (j == thread_id) {
                continue;
            }
            Entry *other = get(j);
            {
                Wait wait;
                while (other->choosing) wait.pause();
            }
            AcquireFence();  // read their number only after they finished choosing it
            Wait wait;
            while (true) {
                size_t theirs = other->number;
                if (theirs == 0 || theirs > mine || (theirs == mine && j > thread_id)) {
                    break;
                }
                wait.pause();
            }
        }
        AcquireFence();  // the critical section starts after the reads that let us in
    }

    void unlock(size_t thread_id) override {
        ReleaseFence();  // the critical section finishes before we leave the bakery
        get(thread_id)->number = 0;
        Wait::notify(&get(thread_id)->number);
    }

    void destroy() override {
        FREE((void*)_cxl_region, _cxl_region_size);
    }

    std::string name() override {
        return "bakery";
    }

private:
    static constexpr size_t kLine = std::hardware_destructive_interference_size;

    struct Entry {
        volatile size_t number;
        volatile bool choosing;
    };
    static_assert(sizeof(Entry) <= kLine, "a bakery entry must fit in one cache line");

    Entry *get(size_t thread_id) {
        return (Entry*)&_cxl_region[thread_id * kLine];
    }

    volatile char *_cxl_region = nullptr;
    size_t _cxl_region_size = 0;
    size_t num_threads = 0;
};

using BakeryMutex = BasicBakery<>;

#endif // LOCK_BAKERY_MUTEX_CPP
