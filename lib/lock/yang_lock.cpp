#ifndef LOCK_YANG_LOCK_CPP
#define LOCK_YANG_LOCK_CPP

#include "lock.hpp"
#include "wait_policy.hpp"
#include "../utils/cxl_utils.hpp"
#include <stdexcept>
#include <cstring>

// Yang and Anderson (1995): a binary tree of two-thread locks; a thread wins
// its way up from its leaf, spinning only on its own spinners[] slot.
// Starvation-free.
//
// Plain loads and stores with fences (LOCK_PERFORMANCE_PLAN.md, Phase 3);
// the fences restore the sequential consistency the proof assumes (read-side
// fences added 2026-07-14). 2026-11-23: each node's shared state is in one
// ALLOCATE region (it was malloc'd, so `placement = locks` could not place
// it), waiting goes through Wait, and nodes are freed with delete.
template <class Wait>
class YangMutexHelper
{
public:
    bool getSetup(){
        return setup;
    }

    void init(size_t num_threads, size_t starting_thread_id)
    {
        // Zeroed: the ack check in lock() reads a rival's slot, and a rival
        // announced in competitors[] may not have reset its slot yet — with
        // malloc garbage that first-round read took the skip-ack path on
        // values that were never written.
        region_size = sizeof(size_t) * num_threads + sizeof(int) * 3;
        region = (volatile char *)ALLOCATE(region_size);
        if (region == nullptr) {
            throw std::bad_alloc();
        }
        memset((void *)region, 0, region_size);
        this->spinners = (volatile size_t *)region;
        this->competitors = (volatile int *)(region + sizeof(size_t) * num_threads);
        (competitors)[0] = -1;
        (competitors)[1] = -1;
        tiebreaker = competitors + 2;
        *tiebreaker=-1;
        this->setup=true;

        this->num_threads = num_threads;
        this->starting_thread_id = starting_thread_id;
        
        right = new YangMutexHelper();
        left = new YangMutexHelper();
        right->setup = false;
        left->setup = false;
        if (num_threads - (int)(num_threads / 2) > 1)
        {
            right->init(num_threads - (int)(num_threads / 2), starting_thread_id + num_threads / 2);
        }

        if (num_threads / 2 > 1)
        {
            left->init(num_threads / 2, starting_thread_id);
        }
    }
    void lock(size_t thread_id)
    {

        // lock all subtrees
        if (side(thread_id) && right->getSetup())
        {
            // right->lock(thread_id);
            right->lock(thread_id);
        }
        if (!side(thread_id) && left->getSetup())
        {
            // left->lock(thread_id);
            left->lock(thread_id);
        }
        // do the main locking sequence
        (competitors)[side(thread_id)] = thread_id;     
        Fence();
        *tiebreaker = thread_id;
        Fence();
        spinners[thread_id-starting_thread_id] = 0;
        Fence();
        // Yang–Anderson's proof assumes sequential consistency. The doorway
        // STORES above are fenced, but the entry-protocol LOADS below must be
        // fenced too: on arm64 plain loads reorder freely (control
        // dependencies do not order loads), and two legal reorderings —
        // hoisting the ack check above the tiebreaker read, and re-reading a
        // stale tiebreaker after leaving the first wait loop — let both
        // sides skip/miss the ack handshake and deadlock (deterministic at
        // 5T pre-fix, flaky at 6T/12T).
        int rival = (competitors)[1 - side(thread_id)];
        Fence();
        if (rival != -1)
        { // there is someone competing
            if (*tiebreaker == static_cast<int>(thread_id))
            { // this thread_id either set the tiebreaker after the rival, or the rival has yet to set
                Fence();
                if (spinners[rival-starting_thread_id] == 0)
                {
                    spinners[rival-starting_thread_id] = 1; // tell the rival that we have updated the tiebreaker
                    Fence();
                }

                // Spin-then-yield (LockSpinWait) rather than raw spinning:
                // with more runnable threads than cores a raw spinner burns
                // the cycles its rival needs to reach its own store, stalling
                // whole runs (observed multi-second hangs at 12T on 8 cores).
                Wait wait;
                while (spinners[thread_id-starting_thread_id] == 0)
                {
                    wait.pause();
                } // wait until rival either says they updated tiebreaker or they have finished crit section
                Fence();

                if (*tiebreaker == static_cast<int>(thread_id))
                { // we were later in setting tiebreaker
                    while (spinners[thread_id-starting_thread_id] !=2)
                    {
                        wait.pause();
                    } // wait for rival to unlock

                }
            }
        }
        // Acquire side: critical-section accesses must not be reordered
        // above the grant observation; the lock has to provide this itself
        // rather than relying on callers fencing inside their CS.
        Fence();
    }

    void unlock(size_t thread_id)
    {                                      // unlike other locks, this takes a good amount of read/writes
        // Release side: the critical section's writes must be visible before
        // this side is seen as no longer competing / before the rival is
        // freed — without this the lock only worked for callers that fenced
        // inside their CS (as the benchmark does).
        Fence();
        (competitors)[side(thread_id)]=-1; // this side is no longer competing
        Fence();
        int rival = *tiebreaker;           // find out if you have a rival

        if (rival != static_cast<int>(thread_id))
        {                        // you have a competitor who is waiting
            spinners[rival-starting_thread_id] = 2; // free the competitor
            Fence();
        }
        if (side(thread_id) && right->getSetup())
        {
            right->unlock(thread_id);
        }
        if (!side(thread_id) && left->getSetup())
        {
            left->unlock(thread_id);
        }
    }
    void destroy() {
        if (region) {
            FREE((void *)region, region_size);
            region = nullptr;
        }
        if (left){left->destroy();}
        if (right){right->destroy();}
        delete left;
        delete right;
        left = right = nullptr;
    };

private:
    int side(size_t thread_id)
    {
        if (thread_id < starting_thread_id + (num_threads / 2))
        {
            return 0;
        }
        return 1;
    }

    volatile char *region = nullptr;
    size_t region_size = 0;
    volatile size_t *spinners = nullptr;
    volatile int *competitors = nullptr;
    volatile int *tiebreaker = nullptr;

    size_t num_threads;
    size_t starting_thread_id;
    YangMutexHelper *left = nullptr;
    YangMutexHelper *right = nullptr;
    bool setup = false;
};

template <class Wait = lockwait::SpinThenYield>
class BasicYang : public virtual SoftwareMutex
{
public:
    void init(size_t num_threads) override
    {
        //maybe use something of smaller size
        this->num_threads = num_threads;
        helper_ = new YangMutexHelper<Wait>();
        helper_->init(num_threads, 0);
    }

    void lock(size_t thread_id) override
    {
        helper_->lock(thread_id);
    }
    void unlock(size_t thread_id) override
    {
        helper_->unlock(thread_id);
    }
    void destroy() override
    {
        helper_->destroy();
    }

    std::string name() override { return "yang"; };

private:
    size_t num_threads;
    YangMutexHelper<Wait>* helper_;
};

using YangMutex = BasicYang<>;

#endif // LOCK_YANG_LOCK_CPP
