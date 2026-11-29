#ifndef LOCK_SZYMANSKI_CPP
#define LOCK_SZYMANSKI_CPP

#include "lock.hpp"
#include "wait_policy.hpp"
#include "../utils/cxl_utils.hpp"
#include <cstring>
#include <new>
#include <string>

// Szymanski (1988): a waiting room with a door. flags[i]: 0 outside, 1 wants
// in, 2 waiting for others to enter, 3 in the doorway, 4 behind the door.
// Linear waiting.
//
// Plain loads and stores with fences (LOCK_PERFORMANCE_PLAN.md, Phase 3). It
// used std::atomic stores and loads with explicit seq_cst ordering and no
// fence (an xchg per store on x86), and kept its flags in a std::vector,
// outside the ALLOCATE region (so `placement = locks` could not place them).
// Each ordering the algorithm needs is written out now; consecutive stores to
// the same flag stay in order without a fence.
template <class Wait = lockwait::Yield>
class BasicSzymanski : public virtual SoftwareMutex {
public:
    void init(size_t n_threads) override {
        num_threads = n_threads;
        region_size = sizeof(int) * num_threads;
        flags = (volatile int*)ALLOCATE(region_size);
        if (flags == nullptr) {
            throw std::bad_alloc();
        }
        memset((void*)flags, 0, region_size);
    }

    void lock(size_t id) override {
        flags[id] = 1;  // want to enter
        Fence();  // visible before we read the others' flags
        for (size_t j = 0; j < num_threads; ++j) {
            if (j == id) continue;
            Wait wait;
            while (flags[j] >= 3) wait.pause();  // wait for the door to open
        }
        flags[id] = 3;  // in the doorway
        Fence();  // visible before we look for threads that want in
        bool waiting = false;
        for (size_t j = 0; j < num_threads; ++j) {
            if (j == id) continue;
            if (flags[j] == 1) {
                waiting = true;
                break;
            }
        }
        if (waiting) {
            flags[id] = 2;  // wait for them to enter
            Fence();  // visible before we look for a thread behind the door
            Wait wait;
            while (true) {
                bool someone_in = false;
                for (size_t j = 0; j < num_threads; ++j) {
                    if (flags[j] == 4) {
                        someone_in = true;
                        break;
                    }
                }
                if (someone_in) break;
                wait.pause();
            }
            flags[id] = 3;
        }
        flags[id] = 4;  // behind the door
        Fence();  // visible before we wait for the lower ids
        for (size_t j = 0; j < id; ++j) {
            Wait wait;
            while (flags[j] >= 2) wait.pause();
        }
        AcquireFence();  // the critical section starts after the reads that let us in
    }

    void unlock(size_t id) override {
        // Exit: wait until no higher id is still between the doorway and the door.
        for (size_t j = id + 1; j < num_threads; ++j) {
            Wait wait;
            while (true) {
                int val = flags[j];
                if (val == 0 || val == 1 || val == 4) break;
                wait.pause();
            }
        }
        ReleaseFence();  // the critical section finishes before we leave
        flags[id] = 0;
        Wait::notify(&flags[id]);
    }

    void destroy() override {
        FREE((void*)flags, region_size);
    }

    std::string name() override {
        return "szymanski";
    }

private:
    size_t num_threads = 0;
    size_t region_size = 0;
    volatile int *flags = nullptr;
};

using SzymanskiLock = BasicSzymanski<>;

#endif // LOCK_SZYMANSKI_CPP
