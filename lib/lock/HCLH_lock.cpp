#include "lock.hpp"
#include "../utils/cxl_utils.hpp"
#include "../utils/region_layout.hpp"

#include <atomic>
#include <cstdint>
#include <new>

// HCLH: the hierarchical CLH lock (Luchangco, Nussbaum and Shavit, Euro-Par
// 2006), after libslock's src/hclh.c.
//
// One CLH queue per cluster and one global CLH queue. A thread swaps its node
// onto its cluster's queue and spins on its predecessor there. Either the
// predecessor hands it the lock, or the predecessor turns out to be the last
// node of a batch already moved to the global queue (or the queue was empty):
// then this thread is the cluster master. It moves everything from its own
// node to the cluster's tail to the global queue in one swap, marks that last
// node, and spins on the batch before its own. Within a batch the lock
// passes between threads of one cluster, and the batches take turns in FIFO
// order. A thread is in a batch at most once, so nobody starves.
//
// Rewritten 2026-12-03. The code under this name until then had `next`
// pointers and waiters spinning on their own nodes, level by level (the HMCS
// shape), with a threshold its test never reached, and it starved threads.
// Results named hclh from before that are that lock's.
//
// The three fields a local waiter looks at are in one word, so it never sees
// half of a change. That matters when the node is recycled: the waiter is
// still looking at a node that a thread of another cluster has taken over,
// and must see either the old node (spliced) or the new one (other cluster).
//
// Every store to a word is by the only thread that may write it at that
// moment: the owner before it enqueues the node, the master that splices it
// (before that master waits, so before the owner can get the lock), the owner
// at release, and then the thread that recycles it. So no store needs a
// compare-and-swap; libslock recycles with one.
//
// A thread must stay in its cluster: a waiter takes a recycled node for its
// predecessor's if the new owner has moved to the waiter's cluster. The
// cluster is therefore fixed by the thread id, not read from the CPU.
//
// TODO(topology): the cluster is thread_id / HCLH_THREADS_PER_CLUSTER, not the
// thread's real NUMA node. It matches the machine only if threads are pinned
// in order (pin = compact) and this is the number of threads per node.
// The benchmark can now pin threads and knows each thread's CPU
// (scripts/topology.py, --cpus); map threads from that instead.
// Deferred until there is a multi-socket machine to test on. See
// LOCK_PERFORMANCE_PLAN.md.
#ifndef HCLH_THREADS_PER_CLUSTER
#define HCLH_THREADS_PER_CLUSTER 8
#endif

namespace hclh {

class HCLHMutex : public virtual SoftwareMutex {
public:
    struct Node {
        std::atomic<uint32_t> word;   // cluster id, kSpliced, kMustWait
    };

    // Read and written by its own thread only.
    struct PerThread {
        Node *mine;         // enqueued by the next (or current) acquisition
        Node *predecessor;  // whose release let this thread in; its next node
        uint32_t cluster;
    };

    void init(size_t num_threads) override {
        size_t clusters = (num_threads + HCLH_THREADS_PER_CLUSTER - 1) / HCLH_THREADS_PER_CLUSTER;

        RegionLayout layout;
        auto global_handle = layout.reserve_strided_array<std::atomic<Node*>>(1);
        locals_handle_ = layout.reserve_strided_array<std::atomic<Node*>>(clusters);
        auto nodes_handle = layout.reserve_strided_array<Node>(num_threads + 1);
        threads_handle_ = layout.reserve_strided_array<PerThread>(num_threads);

        region_size_ = layout.total_size();
        region_ = (volatile char *)ALLOCATE(region_size_);

        for (size_t i = 0; i < clusters; i++) {
            new (local_tail(i)) std::atomic<Node*>{nullptr};
        }
        for (size_t i = 0; i < num_threads; i++) {
            uint32_t cluster = static_cast<uint32_t>(i / HCLH_THREADS_PER_CLUSTER);
            Node *node = RegionLayout::resolve_strided(nodes_handle, region_, i);
            new (node) Node{enqueued(cluster)};
            new (per_thread(i)) PerThread{node, nullptr, cluster};
        }
        // The extra node starts as the global tail, already released and in no
        // thread's cluster, so the lock starts free and the global tail is
        // never null.
        Node *first = RegionLayout::resolve_strided(nodes_handle, region_, num_threads);
        new (first) Node{static_cast<uint32_t>(clusters) << kClusterShift};
        global_tail_ = RegionLayout::resolve_strided(global_handle, region_, 0);
        new (global_tail_) std::atomic<Node*>{first};
    }

    void lock(size_t thread_id) override {
        PerThread *self = per_thread(thread_id);
        std::atomic<Node*> *local = local_tail(self->cluster);

        // libslock spells both swaps as compare-and-swap loops. The release
        // half publishes our node's word, the acquire half shows us the
        // predecessor's.
        Node *predecessor = local->exchange(self->mine, std::memory_order_acq_rel);
        if (predecessor != nullptr && granted_by(predecessor, self->cluster)) {
            self->predecessor = predecessor;
            return;
        }

        // Cluster master. The short pause (libslock's) lets others of the
        // cluster join the batch.
        LockSpinHint();
        LockSpinHint();
        Node *batch_tail = local->load(std::memory_order_acquire);
        predecessor = global_tail_->exchange(batch_tail, std::memory_order_acq_rel);
        // The batch's last thread cannot get the lock before we do, so its
        // node is as it was enqueued. Whoever waits on it is the next master.
        batch_tail->word.store(enqueued(self->cluster) | kSpliced, std::memory_order_release);

        unsigned spins = 0;
        while (predecessor->word.load(std::memory_order_acquire) & kMustWait) {
            LockSpinWait(spins);
        }
        self->predecessor = predecessor;
    }

    void unlock(size_t thread_id) override {
        PerThread *self = per_thread(thread_id);
        Node *released = self->mine;
        Node *recycled = self->predecessor;

        released->word.store(released->word.load(std::memory_order_relaxed) & ~kMustWait,
                             std::memory_order_release);

        // The predecessor's node is ours now. A thread of its old cluster may
        // still be looking at it, and sees another cluster's node.
        recycled->word.store(enqueued(self->cluster), std::memory_order_release);
        self->mine = recycled;
    }

    void destroy() override {
        FREE((void*)region_, region_size_);
    }

    std::string name() override {
        return "hclh";
    }

private:
    static constexpr uint32_t kMustWait = 1;       // the successor must wait
    static constexpr uint32_t kSpliced = 2;        // last node of a batch in the global queue
    static constexpr uint32_t kClusterShift = 2;

    // The word of a node that is, or is about to be, in its cluster's queue.
    static constexpr uint32_t enqueued(uint32_t cluster) {
        return (cluster << kClusterShift) | kMustWait;
    }

    // Wait on the local predecessor: true if it hands us the lock, false if
    // its batch has left and we are the cluster master.
    static bool granted_by(Node *predecessor, uint32_t cluster) {
        unsigned spins = 0;
        while (true) {
            uint32_t word = predecessor->word.load(std::memory_order_acquire);
            if ((word >> kClusterShift) != cluster || (word & kSpliced)) {
                return false;
            }
            if (!(word & kMustWait)) {
                return true;
            }
            LockSpinWait(spins);
        }
    }

    std::atomic<Node*> *local_tail(size_t cluster) {
        return RegionLayout::resolve_strided(locals_handle_, region_, cluster);
    }
    PerThread *per_thread(size_t thread_id) {
        return RegionLayout::resolve_strided(threads_handle_, region_, thread_id);
    }

    volatile char *region_ = nullptr;
    size_t region_size_ = 0;
    std::atomic<Node*> *global_tail_ = nullptr;
    RegionLayout::StridedHandle<std::atomic<Node*>> locals_handle_{};
    RegionLayout::StridedHandle<PerThread> threads_handle_{};
};

}  // namespace hclh
