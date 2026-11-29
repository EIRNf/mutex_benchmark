#ifndef LOCK_TREE_ELEVATOR_CPP
#define LOCK_TREE_ELEVATOR_CPP

#include "cxl_utils.hpp"
#include "lock.hpp"
#include "wait_policy.hpp"
#include "spin_lock.hpp"
#include <math.h>
#include <new>
#include <stdexcept>
#include <string.h>

// Tree elevator lock. A waiter writes its id up its path in a tournament
// tree (val[]) and spins on its own flag; the holder of a small waker lock
// also watches a shared "free" flag. unlock() walks the tree for waiting
// siblings along its path, queues them in a ring, and grants the next one,
// or sets the free flag. Bounded overtaking.
//
// One implementation for the padded and the packed layouts
// (LOCK_PERFORMANCE_PLAN.md, Phase 3): kFlagStride is the distance between
// flags, a cache line (tree_*_elevator) or one byte (tree_*_elevator_nca).
// The two used to be separate copies that ordered memory differently (val[]
// std::atomic in both, flags volatile in one and std::atomic in the other).
// Plain loads and stores with fences; 2026-11-23: acquire fence at the end
// of lock(), and a release fence before every grant (the ring queue is plain
// memory the next holder reads). Word-sized fields come first in the region,
// so nothing is misaligned whatever the stride (the packed copy once crashed
// on arm64 with an unaligned atomic).
template <class WakerLock, size_t kFlagStride, class Wait = lockwait::SpinThenYield>
class BasicTreeElevator : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        size_t ring = 1;
        while (ring < num_threads) {
            ring *= 2;
        }
        this->num_threads = num_threads;
        this->leaf_depth = depth(leaf(0));

        size_t val_size = sizeof(size_t) * (num_threads * 2 + 1);
        size_t queue_buffer_size = sizeof(size_t) * ring;
        size_t queue_size = sizeof(Queue);
        size_t flag_size = round_up(kFlagStride * (num_threads + 1), sizeof(size_t));
        size_t waker_lock_size = WakerLock::get_cxl_region_size(num_threads);
        _cxl_region_size = val_size + queue_buffer_size + queue_size + flag_size + waker_lock_size;
        _cxl_region = (volatile char*)ALLOCATE(_cxl_region_size);
        if (_cxl_region == nullptr) {
            throw std::bad_alloc();
        }

        size_t offset = 0;
        this->val = (volatile size_t*)&_cxl_region[offset];
        offset += val_size;
        this->queue_buffer = (size_t*)&_cxl_region[offset];
        offset += queue_buffer_size;
        this->queue = (Queue*)&_cxl_region[offset];
        offset += queue_size;
        this->flags = &_cxl_region[offset];
        offset += flag_size;
        this->designated_waker_lock.region_init(num_threads, &_cxl_region[offset]);

        for (size_t i = 0; i < num_threads * 2; i++) {
            this->val[i] = num_threads;  // num_threads means "not a thread"
        }
        val[num_threads * 2] = num_threads;  // optimization mentioned in the paper
        memset((void*)this->flags, 0, flag_size);
        *flag(num_threads) = true;  // the free flag: the lock starts free

        // A power-of-two ring, so indices wrap with a mask.
        this->queue->index_mask = ring - 1;
        this->queue->ring_start = 0;
        this->queue->ring_end = 0;
    }

    void lock(size_t thread_id) override {
        volatile bool *my_flag = flag(thread_id);
        for (size_t node = leaf(thread_id); node > 1; node = parent(node)) {
            val[node] = thread_id;
        }
        if (designated_waker_lock.trylock(thread_id)) {
            // We are the designated waker: we also take the lock when an
            // unlocker saw nobody waiting and set the free flag.
            Fence();  // our path and the waker lock are settled before we watch the flags
            volatile bool *free_flag = flag(num_threads);
            Wait wait;
            while (*my_flag == false && *free_flag == false) {
                wait.pause();
            }
            *free_flag = false;
            designated_waker_lock.unlock(thread_id);  // its release orders the reset above
        } else {
            Wait wait;
            while (*my_flag == false) {
                wait.pause();
            }
        }
        val[leaf(thread_id)] = num_threads;
        *my_flag = false;
        AcquireFence();  // the critical section starts after the grant is seen
    }

    void unlock(size_t thread_id) override {
        // Walk from our leaf to the root and queue the waiting sibling at each
        // level (the root has no sibling).
        size_t node = leaf(thread_id);
        for (int j = static_cast<int>(leaf_depth); j >= 0; --j) {
            size_t k = val[sibling(path_climbing(node, static_cast<size_t>(j)))];
            if (val[leaf(k)] < num_threads) {
                val[leaf(k)] = num_threads;
                enqueue(k);
            }
        }
        // Each grant comes after a release fence: the critical section and the
        // ring's updates (plain memory the next holder reads) finish first.
        if (!queue_empty()) {
            size_t next = dequeue();
            ReleaseFence();
            *flag(next) = true;
            Wait::notify(flag(next));
        } else {
            ReleaseFence();
            *flag(num_threads) = true;  // nobody waiting: the lock is free
            Wait::notify(flag(num_threads));
        }
    }

    void destroy() override {
        FREE((void*)_cxl_region, _cxl_region_size);
    }

    // The registered name: tree_<waker>_elevator, _nca for the packed layout.
    std::string name() override {
        return std::string("tree_") + WakerLock::waker_name() + "_elevator" + (kFlagStride == 1 ? "_nca" : "");
    }

private:
    struct Queue {
        size_t index_mask;
        size_t ring_start;
        size_t ring_end;
    };

    static size_t round_up(size_t n, size_t to) { return (n + to - 1) / to * to; }

    // depth(1) == 0, depth(2) == 1, ...; val starts at index 1.
    size_t depth(size_t p) { return (size_t)log2(p); }
    size_t sibling(size_t p) { return p ^ 1; }
    size_t parent(size_t p) { return p >> 1; }
    size_t leaf(size_t n) { return n + num_threads; }
    // The ancestor `climb` levels above p.
    size_t path_climbing(size_t p, size_t climb) { return p >> climb; }

    void enqueue(size_t x) { queue_buffer[(queue->ring_end++) & queue->index_mask] = x; }
    size_t dequeue() { return queue_buffer[(queue->ring_start++) & queue->index_mask]; }
    // The unlocking thread is never in the queue, so at most num_threads - 1
    // entries are queued and a full ring is never mistaken for an empty one.
    bool queue_empty() { return queue->ring_start == queue->ring_end; }

    // Flag of a thread; index num_threads is the free flag.
    volatile bool *flag(size_t thread_id) { return (volatile bool*)&flags[thread_id * kFlagStride]; }

    volatile char *_cxl_region = nullptr;
    size_t _cxl_region_size = 0;
    WakerLock designated_waker_lock;
    Queue *queue = nullptr;
    size_t *queue_buffer = nullptr;
    volatile size_t *val = nullptr;
    volatile char *flags = nullptr;
    size_t num_threads = 0;
    size_t leaf_depth = 0;
};

template <class WakerLock>
using TreeElevatorMutex = BasicTreeElevator<WakerLock, std::hardware_destructive_interference_size>;

#endif // LOCK_TREE_ELEVATOR_CPP
