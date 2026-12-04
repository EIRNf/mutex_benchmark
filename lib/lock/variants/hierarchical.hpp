#ifndef LOCK_VARIANTS_HIERARCHICAL_HPP
#define LOCK_VARIANTS_HIERARCHICAL_HPP

#pragma once

// Variants of the hierarchical locks (LOCK_ALIGNMENT_PLAN.md, R5): padding,
// state in ALLOCATE memory, and clusters that are L3 caches (../cluster_map.hpp).
// The steps build on each other, so each is compared with the one before it
// as well as with the registered lock.
//
// Since 2026-12-04 the registered hmcs, cohortPTicket, hclh and hbo have
// NUMA-node clusters and their state in ALLOCATE memory. The `Now` choices
// below are the registered locks as they were before (made-up clusters, heap
// memory), so `+pad`, `+region`, `+plain` and `+100` compare with that older
// code, and the `+l3` variants differ from today's registered locks mainly in
// the kind of cluster.

#include <vector>

#include "../cluster_map.hpp"
#include "common.hpp"

namespace variants {

using lock_clusters::ClusterMap;
using lock_clusters::kNoCluster;

// A thread's cluster, asked for once, at its first lock(). On the thread's
// own line; `unknown` until then. L3 caches for the +l3 variants, NUMA nodes
// for the ports of references that use NUMA nodes.
template <lock_clusters::Kind kKind>
struct alignas(kLine) ThreadClusterOf {
    unsigned cluster = kNoCluster;
    unsigned get(std::size_t thread_id, unsigned clusters) {
        if (cluster == kNoCluster) cluster = ClusterMap::get(kKind).cluster_of_this_thread(thread_id) % clusters;
        return cluster;
    }
};
using ThreadCluster = ThreadClusterOf<lock_clusters::Kind::L3>;
using NumaThreadCluster = ThreadClusterOf<lock_clusters::Kind::Numa>;

// ─── HMCS ────────────────────────────────────────────────────────────────────
struct HmcsNow {
    static constexpr bool kPadded = false;   // queue nodes and tails on their own lines
    static constexpr bool kRegion = false;   // state in an ALLOCATE region (implies kPadded)
    static constexpr bool kL3 = false;       // two levels, L3 caches under the root
    static constexpr uint64_t kThreshold = 8;  // hand-offs inside a leaf before it passes the lock on
};
struct HmcsPad : HmcsNow { static constexpr bool kPadded = true; };
struct HmcsRegion : HmcsPad { static constexpr bool kRegion = true; };
struct HmcsL3 : HmcsRegion { static constexpr bool kL3 = true; };
// LiTL's hmcs.c: 100 hand-offs.
struct HmcsL3x100 : HmcsL3 { static constexpr uint64_t kThreshold = 100; };

template <class Choice>
class HmcsVariant : public SoftwareMutex {
    enum Status : uint64_t { kCohortStart = 1, kAcquireParent = UINT64_MAX - 1, kWait = UINT64_MAX };
    static constexpr std::size_t kPad = Choice::kPadded ? kLine : 8;

    struct alignas(kPad) QNode {
        std::atomic<QNode *> next{nullptr};
        std::atomic<uint64_t> status{0};
    };
    struct alignas(kPad) HNode {
        std::atomic<QNode *> tail{nullptr};
        HNode *parent = nullptr;
        uint64_t threshold = 0;
        QNode node;                          // this level's place in its parent's queue
    };
    struct alignas(kLine) PerThread {
        HNode *leaf = nullptr;
    };

public:
    void init(size_t num_threads) override {
        // The registered lock's made-up shape (TODO(topology)): 8 threads to a
        // core, up to 16 cores to a socket. Below 129 threads: one socket.
        const unsigned cores = Choice::kL3 ? 0 : static_cast<unsigned>(std::min<std::size_t>(16, (num_threads + 7) / 8));
        const unsigned sockets = Choice::kL3 ? 0 : static_cast<unsigned>(std::min<std::size_t>(8, (num_threads + 127) / 128));
        leaves_ = Choice::kL3 ? ClusterMap::get().clusters(num_threads) : cores * sockets;
        middles_ = sockets;

        if constexpr (Choice::kRegion) {
            const std::size_t size = sizeof(QNode) * num_threads + sizeof(HNode) * (1 + middles_ + leaves_);
            char *cursor = const_cast<char *>(region_.allocate(size));
            for (std::size_t i = 0; i < num_threads; i++, cursor += sizeof(QNode)) nodes_.push_back(new (cursor) QNode);
            for (std::size_t i = 0; i < 1 + middles_ + leaves_; i++, cursor += sizeof(HNode)) levels_.push_back(new (cursor) HNode);
        } else {
            for (std::size_t i = 0; i < num_threads; i++) nodes_.push_back(new QNode);
            for (std::size_t i = 0; i < 1 + middles_ + leaves_; i++) levels_.push_back(new HNode);
        }
        // levels_: root, then sockets, then leaves.
        levels_[0]->threshold = std::max(1u, sockets);
        for (unsigned s = 0; s < middles_; s++) {
            levels_[1 + s]->parent = levels_[0];
            levels_[1 + s]->threshold = cores;
        }
        for (unsigned l = 0; l < leaves_; l++) {
            leaf(l)->parent = Choice::kL3 ? levels_[0] : levels_[1 + l / cores];
            leaf(l)->threshold = Choice::kThreshold;
        }
        threads_ = std::vector<PerThread>(num_threads);
        if constexpr (!Choice::kL3) {
            for (std::size_t i = 0; i < num_threads; i++) threads_[i].leaf = leaf(static_cast<unsigned>(i / 8 % leaves_));
        }
        clusters_ = std::vector<ThreadCluster>(Choice::kL3 ? num_threads : 0);
    }

    void lock(size_t thread_id) override {
        if constexpr (Choice::kL3) {
            if (threads_[thread_id].leaf == nullptr) {
                threads_[thread_id].leaf = leaf(clusters_[thread_id].get(thread_id, leaves_));
            }
        }
        acquire(threads_[thread_id].leaf, nodes_[thread_id]);
    }

    void unlock(size_t thread_id) override { release(threads_[thread_id].leaf, nodes_[thread_id]); }

    void destroy() override {
        if constexpr (!Choice::kRegion) {
            for (QNode *node : nodes_) delete node;
            for (HNode *level : levels_) delete level;
        }
        nodes_.clear();
        levels_.clear();
        region_.free();
    }

    std::string name() override { return "hmcs"; }

private:
    HNode *leaf(unsigned index) { return levels_[1 + middles_ + index]; }

    static void acquire(HNode *level, QNode *mine) {
        mine->next.store(nullptr, std::memory_order_relaxed);
        mine->status.store(kWait, std::memory_order_relaxed);
        QNode *predecessor = level->tail.exchange(mine, std::memory_order_acq_rel);
        if (predecessor != nullptr) {
            predecessor->next.store(mine, std::memory_order_release);
            unsigned spins = 0;
            uint64_t status;
            while ((status = mine->status.load(std::memory_order_acquire)) == kWait) LockSpinWait(spins);
            if (status != kAcquireParent) return;   // passed within the level
        }
        mine->status.store(kCohortStart, std::memory_order_relaxed);
        if (level->parent != nullptr) acquire(level->parent, &level->node);
    }

    static void release(HNode *level, QNode *mine) {
        const uint64_t count = mine->status.load(std::memory_order_relaxed);   // we hold it: ours
        QNode *successor = mine->next.load(std::memory_order_acquire);
        if (count < level->threshold && successor != nullptr) {
            successor->status.store(count + 1, std::memory_order_release);
            return;
        }
        if (level->parent != nullptr) release(level->parent, &level->node);
        if (successor == nullptr) {
            QNode *expected = mine;
            if (level->tail.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) return;
            unsigned spins = 0;
            while ((successor = mine->next.load(std::memory_order_acquire)) == nullptr) LockSpinWait(spins);
        }
        // The root has nothing above it: kAcquireParent is then just "go".
        successor->status.store(kAcquireParent, std::memory_order_release);
    }

    AlignedRegion region_;
    std::vector<QNode *> nodes_;
    std::vector<HNode *> levels_;
    std::vector<PerThread> threads_;
    std::vector<ThreadCluster> clusters_;
    unsigned leaves_ = 0, middles_ = 0;
};

// ─── Cohort lock: partitioned ticket over ticket ─────────────────────────────
struct CohortNow {
    static constexpr bool kPlainStores = false;  // holder-only counters: stores, not RMW
    static constexpr bool kRegion = false;       // state in an ALLOCATE region
    static constexpr bool kL3 = false;           // a cohort is an L3 cache, not thread id mod 2
    static constexpr unsigned long kThreshold = 64;
};
struct CohortPlain : CohortNow { static constexpr bool kPlainStores = true; };
struct Cohort100 : CohortNow { static constexpr unsigned long kThreshold = 100; };   // LiTL, the paper
struct CohortRegion : CohortNow { static constexpr bool kRegion = true; };
struct CohortL3 : CohortRegion { static constexpr bool kL3 = true; };
struct CohortL3Plain : CohortL3 { static constexpr bool kPlainStores = true; };

template <class Choice>
class CohortVariant : public SoftwareMutex {
    enum State : int { kGlobalRelease = 1, kLocalRelease = 2, kBusy = 3 };

    struct alignas(kLine) Local {
        std::atomic<unsigned long> request{0}, grant{0}, visitors{0};
        std::atomic<int> state{kGlobalRelease};
        unsigned long global_ticket = 0;
    };
    struct alignas(kLine) Grant {
        std::atomic<unsigned long> grant{0};
    };
    struct alignas(kLine) Global {
        std::atomic<unsigned long> request{0};
        Grant *grants = nullptr;     // read by every acquirer, next to the counter, as in the registered lock
    };

public:
    void init(size_t num_threads) override {
        cohorts_ = Choice::kL3 ? ClusterMap::get().clusters(num_threads) : 2;
        slots_ = 2;
        while (slots_ < cohorts_) slots_ *= 2;   // the paper: at least one slot per cohort
        const std::size_t size = sizeof(Global) + sizeof(Local) * cohorts_ + sizeof(Grant) * slots_;
        char *cursor;
        if constexpr (Choice::kRegion) {
            cursor = const_cast<char *>(region_.allocate(size));
        } else {
            heap_ = cursor = (char *)std::aligned_alloc(kLine, size);
            if (cursor == nullptr) throw std::bad_alloc();
        }
        global_ = new (cursor) Global;
        cursor += sizeof(Global);
        locals_ = reinterpret_cast<Local *>(cursor);
        for (unsigned i = 0; i < cohorts_; i++, cursor += sizeof(Local)) new (cursor) Local;
        global_->grants = reinterpret_cast<Grant *>(cursor);
        for (unsigned i = 0; i < slots_; i++, cursor += sizeof(Grant)) new (cursor) Grant;
        clusters_ = std::vector<ThreadCluster>(Choice::kL3 ? num_threads : 0);
    }

    void lock(size_t thread_id) override {
        Local &local = locals_[cohort(thread_id)];
        const unsigned long mine = local.request.fetch_add(1, std::memory_order_acquire);
        unsigned spins = 0;
        while (local.grant.load(std::memory_order_acquire) != mine) LockSpinWait(spins);

        if (local.state.load(std::memory_order_relaxed) == kGlobalRelease) {
            const unsigned long ticket = global_->request.fetch_add(1, std::memory_order_acquire);
            Grant &slot = global_->grants[ticket & (slots_ - 1)];
            spins = 0;
            while (slot.grant.load(std::memory_order_acquire) != ticket) LockSpinWait(spins);
            local.global_ticket = ticket;
            local.visitors.store(0, std::memory_order_relaxed);
        } else if constexpr (Choice::kPlainStores) {
            local.visitors.store(local.visitors.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        } else {
            local.visitors.fetch_add(1, std::memory_order_relaxed);
        }
        local.state.store(kBusy, std::memory_order_relaxed);
    }

    void unlock(size_t thread_id) override {
        Local &local = locals_[cohort(thread_id)];
        const unsigned long grant = local.grant.load(std::memory_order_relaxed);
        const bool alone = local.request.load(std::memory_order_relaxed) - 1 == grant;
        if (alone || local.visitors.load(std::memory_order_relaxed) >= Choice::kThreshold) {
            local.state.store(kGlobalRelease, std::memory_order_relaxed);
            const unsigned long next = local.global_ticket + 1;
            global_->grants[next & (slots_ - 1)].grant.store(next, std::memory_order_release);
        } else {
            local.state.store(kLocalRelease, std::memory_order_relaxed);
        }
        if constexpr (Choice::kPlainStores) local.grant.store(grant + 1, std::memory_order_release);
        else local.grant.fetch_add(1, std::memory_order_release);
    }

    void destroy() override {
        std::free(heap_);
        heap_ = nullptr;
        region_.free();
    }

    std::string name() override { return "cohortPTicket"; }

private:
    unsigned cohort(std::size_t thread_id) {
        if constexpr (Choice::kL3) return clusters_[thread_id].get(thread_id, cohorts_);
        else return static_cast<unsigned>(thread_id % 2);
    }

    AlignedRegion region_;
    char *heap_ = nullptr;
    Global *global_ = nullptr;
    Local *locals_ = nullptr;
    unsigned cohorts_ = 0, slots_ = 0;
    std::vector<ThreadCluster> clusters_;
};

// ─── HCLH with L3 clusters ───────────────────────────────────────────────────
// The registered hclh (HCLH_lock.cpp has the algorithm and its argument) with
// the cluster taken from the machine. A thread's first node gets its cluster
// at its first lock(), while the node is still private. The word's layout, the
// orderings and the waiting are unchanged.
class HclhL3 : public virtual SoftwareMutex {
    struct Node {
        std::atomic<uint32_t> word;
    };
    struct PerThread {
        Node *mine;
        Node *predecessor;
        uint32_t cluster;
    };
    static constexpr uint32_t kMustWait = 1, kSpliced = 2, kShift = 2;
    static constexpr uint32_t enqueued(uint32_t cluster) { return (cluster << kShift) | kMustWait; }

public:
    void init(size_t num_threads) override {
        num_clusters_ = ClusterMap::get().clusters(num_threads);
        RegionLayout layout;
        auto global_handle = layout.reserve_strided_array<std::atomic<Node *>>(1);
        locals_ = layout.reserve_strided_array<std::atomic<Node *>>(num_clusters_);
        auto nodes = layout.reserve_strided_array<Node>(num_threads + 1);
        threads_ = layout.reserve_strided_array<PerThread>(num_threads);
        region_size_ = layout.total_size();
        region_ = (volatile char *)ALLOCATE(region_size_);
        if (region_ == nullptr) throw std::bad_alloc();
        for (unsigned i = 0; i < num_clusters_; i++) new (local_tail(i)) std::atomic<Node *>{nullptr};
        for (std::size_t i = 0; i < num_threads; i++) {
            Node *node = RegionLayout::resolve_strided(nodes, region_, i);
            new (node) Node{0};
            new (per_thread(i)) PerThread{node, nullptr, kNoCluster};
        }
        Node *first = RegionLayout::resolve_strided(nodes, region_, num_threads);
        new (first) Node{num_clusters_ << kShift};
        global_ = RegionLayout::resolve_strided(global_handle, region_, 0);
        new (global_) std::atomic<Node *>{first};
    }

    void lock(size_t thread_id) override {
        PerThread *self = per_thread(thread_id);
        if (self->cluster == kNoCluster) {
            self->cluster = ClusterMap::get().cluster_of_this_thread(thread_id) % num_clusters_;
            self->mine->word.store(enqueued(self->cluster), std::memory_order_relaxed);
        }
        std::atomic<Node *> *local = local_tail(self->cluster);
        Node *predecessor = local->exchange(self->mine, std::memory_order_acq_rel);
        if (predecessor != nullptr && granted_by(predecessor, self->cluster)) {
            self->predecessor = predecessor;
            return;
        }
        LockSpinHint();
        LockSpinHint();
        Node *batch_tail = local->load(std::memory_order_acquire);
        predecessor = global_->exchange(batch_tail, std::memory_order_acq_rel);
        batch_tail->word.store(enqueued(self->cluster) | kSpliced, std::memory_order_release);
        unsigned spins = 0;
        while (predecessor->word.load(std::memory_order_acquire) & kMustWait) LockSpinWait(spins);
        self->predecessor = predecessor;
    }

    void unlock(size_t thread_id) override {
        PerThread *self = per_thread(thread_id);
        Node *released = self->mine;
        Node *recycled = self->predecessor;
        released->word.store(released->word.load(std::memory_order_relaxed) & ~kMustWait, std::memory_order_release);
        recycled->word.store(enqueued(self->cluster), std::memory_order_release);
        self->mine = recycled;
    }

    void destroy() override { FREE((void *)region_, region_size_); }
    std::string name() override { return "hclh"; }

private:
    static bool granted_by(Node *predecessor, uint32_t cluster) {
        unsigned spins = 0;
        while (true) {
            const uint32_t word = predecessor->word.load(std::memory_order_acquire);
            if ((word >> kShift) != cluster || (word & kSpliced)) return false;
            if (!(word & kMustWait)) return true;
            LockSpinWait(spins);
        }
    }
    std::atomic<Node *> *local_tail(std::size_t i) { return RegionLayout::resolve_strided(locals_, region_, i); }
    PerThread *per_thread(std::size_t i) { return RegionLayout::resolve_strided(threads_, region_, i); }

    volatile char *region_ = nullptr;
    std::size_t region_size_ = 0;
    unsigned num_clusters_ = 0;
    std::atomic<Node *> *global_ = nullptr;
    RegionLayout::StridedHandle<std::atomic<Node *>> locals_{};
    RegionLayout::StridedHandle<PerThread> threads_{};
};

// ─── HBO with L3 clusters ────────────────────────────────────────────────────
// The registered hbo (hbo_lock.cpp; back-off by yields, one remote spinner per
// cluster) with the cluster taken from the machine. The flags that were packed
// on one heap line are padded, because clusters now really are apart.
class HboL3 : public SoftwareMutex {
    static constexpr unsigned long kFree = ~0ul;
    static constexpr int kBase = 10, kCap = 1000, kRemoteBase = 50, kRemoteCap = 5000, kAngry = 10;
    struct alignas(kLine) Spinner {
        std::atomic<unsigned long> flag{kFree};
    };

public:
    void init(size_t num_threads) override {
        num_clusters_ = ClusterMap::get().clusters(num_threads);
        spinners_ = std::vector<Spinner>(num_clusters_);
        clusters_ = std::vector<ThreadCluster>(num_threads);
    }

    void lock(size_t thread_id) override {
        const unsigned long mine = clusters_[thread_id].get(thread_id, num_clusters_);
        if (take(mine)) return;
        while (true) {
            const unsigned long holder = lock_.load(std::memory_order_relaxed);
            if (holder == kFree) {
                if (take(mine)) return;
            } else if (holder == mine ? near(mine) : far(mine)) {
                return;
            }
        }
    }

    void unlock(size_t thread_id) override {
        (void)thread_id;
        lock_.store(kFree, std::memory_order_release);
    }
    void destroy() override {}
    std::string name() override { return "hbo"; }

private:
    bool take(unsigned long mine) {
        unsigned long expected = kFree;
        return lock_.compare_exchange_strong(expected, mine, std::memory_order_acquire, std::memory_order_relaxed);
    }
    static void back_off(int *yields, int cap) {
        for (int i = 0; i < *yields; i++) std::this_thread::yield();
        *yields = std::min(*yields * 2, cap);
    }
    // Held in our cluster: try often, until it moves to another one.
    bool near(unsigned long mine) {
        int yields = kBase;
        while (true) {
            back_off(&yields, kCap);
            if (take(mine)) return true;
            if (lock_.load(std::memory_order_relaxed) != mine) {
                back_off(&yields, kCap);
                return false;
            }
        }
    }
    // Held elsewhere: one thread of the cluster tries, seldom at first.
    bool far(unsigned long mine) {
        std::atomic<unsigned long> &spinner = spinners_[mine].flag;
        while (spinner.load(std::memory_order_relaxed) != kFree) std::this_thread::yield();
        spinner.store(mine, std::memory_order_relaxed);
        int yields = kRemoteBase, attempts = 0;
        while (true) {
            back_off(&yields, kRemoteCap);
            const bool taken = take(mine);
            if (taken || lock_.load(std::memory_order_relaxed) == mine) {
                spinner.store(kFree, std::memory_order_relaxed);
                return taken;
            }
            if (++attempts >= kAngry) yields = kBase;
        }
    }

    std::atomic<unsigned long> lock_{kFree};
    unsigned num_clusters_ = 0;
    std::vector<Spinner> spinners_;
    std::vector<ThreadCluster> clusters_;
};

}  // namespace variants

#endif  // LOCK_VARIANTS_HIERARCHICAL_HPP
