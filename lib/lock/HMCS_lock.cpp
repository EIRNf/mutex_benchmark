// Hierarchical MCS lock (Chabbi, Fagan and Mellor-Crummey, PPoPP 2015), two
// levels: one MCS queue per NUMA node under a root MCS queue.
//
// A thread enqueues in its node's queue. The first thread of a batch acquires
// the root on the node's behalf. A holder passes the lock to its successor in
// the same node up to kThreshold times in a row; after that, or when nobody in
// the node waits, it releases the root and tells its successor (if any) to
// acquire the root again.
//
// Since 2026-12-04 (user: test the cohort locks as they were designed):
//   - the clusters are the NUMA nodes that have CPUs (cluster_map.hpp), and a
//     thread takes the node it runs on at its first lock(). Pin threads.
//     MUTEX_BENCH_CLUSTER_SIZE=K makes groups of K thread ids instead (tests).
//   - all state is in one ALLOCATE region, so placement = "locks" reaches it:
//     one line per queue node, and each level's tail on a line apart from the
//     level's own node (the screened hmcs+region, LOCK_ALIGNMENT_PLAN.md R5).
// Until then the hierarchy was made up (8 threads per core, 16 cores per
// socket, by thread number) and the state came from new, outside the CXL
// placement. Results named hmcs from before are that code's. acquire() and
// release() are unchanged.

#include "lock.hpp"
#include "cluster_map.hpp"
#include "../utils/cxl_utils.hpp"
#include "../utils/region_layout.hpp"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <new>

namespace hmcs {

// Per-thread queue node, just like in MCS
struct QNode {
    std::atomic<QNode*> next;
    std::atomic<uint64_t> status;
};

// One level: the root, or one NUMA node's queue.
struct HNode {
    std::atomic<QNode*> tail;
    HNode* parent;             // nullptr at the root
    uint64_t threshold;        // hand-offs inside this level before it lets go
    QNode* node;               // this level's place in its parent's queue (own line)
};

// A thread's queue node and its leaf (nullptr until its first lock()), on
// one line that only this thread and its neighbours in the queue write.
struct ThreadSlot {
    QNode node;
    HNode* leaf;
};

// values from the HMCS paper
enum StatusValues : uint64_t {
    UNLOCKED = 0x0,
    LOCKED = 0x1,
    COHORT_START = 0x1,
    ACQUIRE_PARENT = UINT64_MAX - 1,
    WAIT = UINT64_MAX
};

class HMCSLock : public SoftwareMutex {
public:
    // Hand-offs inside a node before the lock goes back to the root: the
    // registered lock's leaf threshold. LiTL uses 100 (variant hmcs+l3x100).
    static constexpr uint64_t kThreshold = 8;

    std::string name() override { return "hmcs"; }

    void init(size_t n) override {
        num_threads_ = n;
        map_ = &lock_clusters::ClusterMap::get(lock_clusters::Kind::Numa);
        clusters_ = map_->clusters(n);

        RegionLayout layout;
        auto levels = layout.reserve_strided_array<HNode>(1 + clusters_);        // root, then nodes
        auto level_nodes = layout.reserve_strided_array<QNode>(1 + clusters_);
        auto slots = layout.reserve_strided_array<ThreadSlot>(n);
        region_size_ = layout.total_size() + RegionLayout::kAlignSlack;
        raw_ = (volatile char*)ALLOCATE(region_size_);
        volatile char* region = RegionLayout::line_aligned(raw_);

        levels_ = RegionLayout::resolve_strided(levels, region, 0);
        level_stride_ = levels.stride;
        for (unsigned i = 0; i <= clusters_; ++i) {
            QNode* node = RegionLayout::resolve_strided(level_nodes, region, i);
            new (node) QNode{{nullptr}, {UNLOCKED}};
            new (level(i)) HNode{{nullptr}, i == 0 ? nullptr : level(0),
                                  i == 0 ? clusters_ : kThreshold, node};
        }
        slots_ = RegionLayout::resolve_strided(slots, region, 0);
        slot_stride_ = slots.stride;
        for (size_t i = 0; i < n; ++i) {
            new (slot(i)) ThreadSlot{QNode{{nullptr}, {UNLOCKED}}, nullptr};
        }
    }

    void lock(size_t tid) override {
        assert(tid < num_threads_);
        ThreadSlot* self = slot(tid);
        if (self->leaf == nullptr) {
            unsigned cluster = map_->cluster_of_this_thread(tid) % clusters_;
            self->leaf = level(1 + cluster);
        }
        acquire(self->leaf, &self->node);
    }

    void unlock(size_t tid) override {
        ThreadSlot* self = slot(tid);
        release(self->leaf, &self->node);
    }

    void destroy() override {
        FREE((void*)raw_, region_size_);
        raw_ = nullptr;
    }

private:
    HNode* level(size_t i) {
        return reinterpret_cast<HNode*>(reinterpret_cast<char*>(levels_) + i * level_stride_);
    }
    ThreadSlot* slot(size_t i) {
        return reinterpret_cast<ThreadSlot*>(reinterpret_cast<char*>(slots_) + i * slot_stride_);
    }

    // if first in level, it acquires the parent recursively
    // if not first in level, it waits for predecessor to pass lock
    void acquire(HNode* L, QNode* I) {
        I->next.store(nullptr, std::memory_order_relaxed);
        I->status.store(WAIT, std::memory_order_relaxed);

        QNode* pred = L->tail.exchange(I, std::memory_order_acq_rel);

        if (pred == nullptr) {
            I->status.store(COHORT_START, std::memory_order_relaxed);

            if (L->parent != nullptr) {
                acquire(L->parent, L->node);
            }

            return;
        }

        pred->next.store(I, std::memory_order_release);

        uint64_t my_status;

        // spins until your status changes from WAIT
        unsigned spins = 0;
        do {
            my_status = I->status.load(std::memory_order_acquire);
            if (my_status != WAIT) {
                break;
            }
            LockSpinWait(spins);
        } while (true);

        if (my_status == ACQUIRE_PARENT) {
            if (L->parent != nullptr) {
                acquire(L->parent, L->node);
            }
            I->status.store(COHORT_START, std::memory_order_relaxed);
        }
    }

    void release(HNode* L, QNode* I) {
        uint64_t count = I->status.load(std::memory_order_acquire);

        // If we haven't reached threshold and have a successor, pass within cohort
        QNode* succ = I->next.load(std::memory_order_acquire);
        if (count < L->threshold && succ != nullptr) {
            succ->status.store(count + 1, std::memory_order_release);
            return;
        }

        // if you reached the threshold, or no successor, release the lock
        if (L->parent != nullptr) {
            release(L->parent, L->node);
        }

        if (succ != nullptr) {
            // Tell successor to acquire parent, else clear the tail
            succ->status.store(ACQUIRE_PARENT, std::memory_order_release);
        } else {
            QNode* expected = I;
            if (L->tail.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) {
                return;
            }

            // if the tail wasn't cleared, there is a successor
            unsigned spins = 0;
            do {
                succ = I->next.load(std::memory_order_acquire);
                if (succ != nullptr) break;
                LockSpinWait(spins);
            } while (true);

            succ->status.store(ACQUIRE_PARENT, std::memory_order_release);
        }
    }

    volatile char* raw_ = nullptr;
    size_t region_size_ = 0;
    size_t num_threads_ = 0;
    const lock_clusters::ClusterMap* map_ = nullptr;   // from init(); see cluster_map.hpp
    unsigned clusters_ = 1;
    HNode* levels_ = nullptr;
    size_t level_stride_ = 0;
    ThreadSlot* slots_ = nullptr;
    size_t slot_stride_ = 0;
};

}
