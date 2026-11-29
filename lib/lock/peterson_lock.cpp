#include "lock.hpp"
#include "wait_policy.hpp"
#include "../utils/cxl_utils.hpp"
#include "../utils/region_layout.hpp"
#include <stdexcept>

// The filter lock (Peterson's algorithm generalised to n threads): n - 1
// levels; at each, a thread names itself the victim and waits while it is
// the victim and some other thread is at its level or above.
//
// Plain loads and stores with fences (LOCK_PERFORMANCE_PLAN.md, Phase 3). It
// used std::atomic with the default ordering and no explicit fence (an xchg
// per store on x86); each ordering the algorithm needs is written out now.
template <class Wait = lockwait::Spin>
class BasicPeterson : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        // Previously two independent ALLOCATE calls -- under -Dhardware_cxl
        // each is its own NUMA placement decision, so `level` and
        // `last_to_enter` weren't guaranteed to land on the same node even
        // though they're accessed together on every lock()/unlock(). Now
        // carved out of a single region like the other locks in this file.
        RegionLayout layout;
        auto level_handle = layout.reserve_array<int>(num_threads);
        auto last_to_enter_handle = layout.reserve_array<size_t>(num_threads);

        _cxl_region_size = layout.total_size();
        _cxl_region = (volatile char*)ALLOCATE(_cxl_region_size);
        this->level         = RegionLayout::resolve(level_handle, _cxl_region);
        this->last_to_enter = RegionLayout::resolve(last_to_enter_handle, _cxl_region); // Does not need initialization.

        for (size_t i = 0; i < num_threads; i++) {
            this->level[i] = -1;
        }
        this->num_threads = num_threads;
    }

    void lock(size_t thread_id) override {
        for (size_t my_level = 0; my_level < num_threads - 1; my_level++) {
            level[thread_id] = (int)my_level;
            StoreFence();  // our level is visible before we name ourselves the victim
            last_to_enter[my_level] = thread_id;
            Fence();  // both are visible before we read the victim and the others' levels
            Wait wait;
            while (true) {
                if (last_to_enter[my_level] != thread_id) {
                    break;  // someone came after us
                }
                bool other_thread_higher = false;
                for (size_t other_thread_id = 0; other_thread_id < num_threads; other_thread_id++) {
                    if (other_thread_id != thread_id && level[other_thread_id] >= (int)my_level) {
                        other_thread_higher = true;
                        break;
                    }
                }
                if (!other_thread_higher) {
                    break;  // nobody is at our level or above
                }
                wait.pause();
            }
        }
        AcquireFence();  // the critical section starts after the reads that let us in
    }

    void unlock(size_t thread_id) override {
        ReleaseFence();  // the critical section finishes before we leave the levels
        level[thread_id] = -1;
        Wait::notify(&level[thread_id]);
    }

    void destroy() override {
        FREE((void*)_cxl_region, _cxl_region_size);
    }

    std::string name() override {
        return "peterson";
    }

private:
    volatile char *_cxl_region;
    size_t _cxl_region_size;
    // Could use something smaller than size_t here
    volatile int *level;
    volatile size_t *last_to_enter;
    size_t num_threads;
};

using PetersonMutex = BasicPeterson<>;
