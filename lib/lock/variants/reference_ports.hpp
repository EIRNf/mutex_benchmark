#ifndef LOCK_VARIANTS_REFERENCE_PORTS_HPP
#define LOCK_VARIANTS_REFERENCE_PORTS_HPP

#pragma once

// Ports of LiTL's and libslock's locks, to find out whether they are faster
// than ours in our own harness (LOCK_ALIGNMENT_PLAN.md, R1). Measuring
// controls, not library locks. Each follows its source line by line:
//   LiTL      github.com/multicore-locks/litl, 916469c (src/<name>.c)
//   libslock  github.com/tudordavid/libslock, 3d81d2e (src/<name>.c)
// concurrent-locking is not here: it has no licence to copy under.
//
// What is kept: the algorithm, the order of the accesses, the padding, the
// counter widths, and how a waiter waits.
// What changes, and why:
//   - `volatile` plus compiler barriers becomes std::atomic with acquire loads
//     and release stores. On x86 both are plain mov, so the machine code has
//     the same accesses; on arm64 the originals would be broken and these are
//     correct.
//   - Memory comes from ALLOCATE (aligned), queue nodes included, so that
//     placement = "locks" moves them as it moves ours.
//   - No condition variables, and so none of LiTL's extra pthread mutex.
//   - A NUMA node becomes a cluster from ../cluster_map.hpp (NUMA nodes with
//     CPUs, as the references; L3 caches until 2026-12-04), asked for once per
//     thread. LiTL reads it with rdtscp on every acquisition.
//   - libslock's cycle counts for delays are taken as 4 cycles per ns.
//
// ─── Licences ────────────────────────────────────────────────────────────────
// LiTL:     The MIT License (MIT)
//           Copyright (c) 2016 Hugo Guiroux <hugo.guiroux at gmail dot com>
//           ticket:  Copyright (c) 2016 Lockless Inc
//           mcs:     Copyright (c) 2010-2011 UPMC: Jean-Pierre Lozi, Gaël
//                    Thomas, Florian David, Julia Lawall, Gilles Muller
//           backoff: after Concurrency Kit (ck_backoff.h)
// libslock: The MIT License (MIT)
//           Copyright (c) 2013 Tudor Alexandru David
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to
// deal in the Software without restriction, including without limitation the
// rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
// sell copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include <cstdint>
#include <vector>

#include "../cluster_map.hpp"
#include "common.hpp"
#include "hierarchical.hpp"

namespace variants::reference {

inline constexpr auto kRelaxed = std::memory_order_relaxed;
inline constexpr auto kAcquire = std::memory_order_acquire;
inline constexpr auto kRelease = std::memory_order_release;

inline void nop_rep(uint32_t count) {
    for (uint32_t i = 0; i < count; i++) __asm__ __volatile__("nop");
}

// A lock that is one padded object of type State in an aligned region.
template <class State>
class OneState : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        (void)num_threads;
        s = new ((void *)region_.allocate(sizeof(State))) State;
    }
    void destroy() override { region_.free(); }
    std::string name() override { return "reference"; }

protected:
    State *s = nullptr;

private:
    AlignedRegion region_;
};

struct alignas(kLine) ByteFlag {
    std::atomic<uint8_t> value{0};
};

// ─── Spin ────────────────────────────────────────────────────────────────────
// LiTL spinlock.c: CAS to take and CAS to release.
class LitlSpinlock : public OneState<ByteFlag> {
public:
    void lock(size_t) override {
        uint8_t expected = 0;
        while (!s->value.compare_exchange_strong(expected, 1)) {
            expected = 0;
            LockSpinHint();
        }
    }
    void unlock(size_t) override {
        uint8_t expected = 1;
        s->value.compare_exchange_strong(expected, 0);
    }
};

// libslock spinlock.c (LiTL spinlockepfl.c): test-and-set with a pause.
class SlockSpinlock : public OneState<ByteFlag> {
public:
    void lock(size_t) override {
        while (s->value.exchange(1, kAcquire)) LockSpinHint();
    }
    void unlock(size_t) override { s->value.store(0, kRelease); }
};

// LiTL backoff.c: reads, backing off from 512 hints to about a million.
class LitlBackoff : public OneState<ByteFlag> {
public:
    void lock(size_t) override {
        unsigned delay = 1 << 9;
        while (true) {
            while (s->value.load(kRelaxed) != 0) {
                hints(delay);
                if (delay < (1 << 20) - 1) delay *= 2;
            }
            if (!s->value.exchange(1, kAcquire)) return;
        }
    }
    void unlock(size_t) override { s->value.store(0, kRelease); }
};

// libslock ttas.c, the build without OPTERON_OPTIMIZE: a random delay after a
// lost race, under a limit kept per thread that doubles to 1,000 cycles and
// never shrinks.
class SlockTtas : public OneState<ByteFlag> {
    struct alignas(kLine) PerThread {
        uint32_t limit = 1;
        uint64_t x = 0, y = 362436069, z = 521288629;
    };

public:
    void init(size_t num_threads) override {
        OneState::init(num_threads);
        threads_ = std::vector<PerThread>(num_threads);
        for (std::size_t i = 0; i < num_threads; i++) threads_[i].x = 123456789 + 7919 * i;
        hints_per_1000_cycles_ = hints_for_ns(250);
    }
    void lock(size_t thread_id) override {
        while (true) {
            while (s->value.load(kRelaxed) == 1) {}
            if (!s->value.exchange(1, kAcquire)) return;
            PerThread &me = threads_[thread_id];
            me.x ^= me.x << 16;
            me.x ^= me.x >> 5;
            me.x ^= me.x << 1;
            const uint64_t t = me.x;
            me.x = me.y;
            me.y = me.z;
            me.z = t ^ me.x ^ me.y;
            const uint64_t cycles = me.z % me.limit;
            me.limit = std::min<uint32_t>(1000, 2 * me.limit);
            hints(static_cast<unsigned>(cycles * hints_per_1000_cycles_ / 1000));
        }
    }
    void unlock(size_t) override { s->value.store(0, kRelease); }

private:
    std::vector<PerThread> threads_;
    unsigned hints_per_1000_cycles_ = 1;
};

// ─── Ticket ──────────────────────────────────────────────────────────────────
struct alignas(kLine) TicketPair {
    std::atomic<uint32_t> grant{0}, request{0};
};

// LiTL ticket.c.
class LitlTicket : public OneState<TicketPair> {
public:
    void lock(size_t) override {
        const uint32_t mine = s->request.fetch_add(1);
        while (s->grant.load(kAcquire) != mine) LockSpinHint();
    }
    void unlock(size_t) override { s->grant.store(s->grant.load(kRelaxed) + 1, kRelease); }
};

// libslock ticket.c, the x86 build without OPTERON_OPTIMIZE: NOPs in
// proportion to the distance, and a yield when more than 20 behind.
class SlockTicket : public OneState<TicketPair> {
public:
    void lock(size_t) override {
        const uint32_t mine = s->request.fetch_add(1);
        while (true) {
            const uint32_t current = s->grant.load(kAcquire);
            if (current == mine) return;
            const uint32_t distance = mine > current ? mine - current : current - mine;
            if (distance > 1) nop_rep(distance * 512);
            else nop_rep(128);
            if (distance > 20) sched_yield();
        }
    }
    void unlock(size_t) override { s->grant.store(s->grant.load(kRelaxed) + 1, kRelease); }
};

// LiTL partitioned.c: the grant in several slots. LiTL has one per NUMA node;
// a host with one node would leave a ticket lock, so this has four.
struct PartitionedState {
    struct alignas(kLine) Slot {
        std::atomic<uint32_t> grant{0};
    };
    alignas(kLine) std::atomic<uint32_t> request{0};
    std::atomic<uint32_t> owner_ticket{0};
    Slot grants[4];
};
class LitlPartitioned : public OneState<PartitionedState> {
public:
    void lock(size_t) override {
        const uint32_t mine = s->request.fetch_add(1);
        while (s->grants[mine % 4].grant.load(kAcquire) != mine) LockSpinHint();
        s->owner_ticket.store(mine, kRelaxed);
    }
    void unlock(size_t) override {
        const uint32_t next = s->owner_ticket.load(kRelaxed) + 1;
        s->grants[next % 4].grant.store(next, kRelease);
    }
};

// ─── Array ───────────────────────────────────────────────────────────────────
// libslock alock.c: the slot is ticket % threads (its array has as many slots
// as the lock has threads), 16-bit flags, one line each.
class SlockAlock : public virtual SoftwareMutex {
    struct alignas(kLine) Shared {
        std::atomic<uint32_t> tail{0};
        uint32_t size = 0;
    };
    struct alignas(kLine) Flag {
        std::atomic<uint16_t> flag{0};
    };
    struct alignas(kLine) PerThread {
        uint32_t my_index = 0;
    };

public:
    void init(size_t num_threads) override {
        char *base = const_cast<char *>(region_.allocate(
            sizeof(Shared) + (sizeof(Flag) + sizeof(PerThread)) * num_threads));
        shared_ = new (base) Shared;
        shared_->size = static_cast<uint32_t>(num_threads);
        flags_ = reinterpret_cast<Flag *>(base + sizeof(Shared));
        threads_ = reinterpret_cast<PerThread *>(flags_ + num_threads);
        for (std::size_t i = 0; i < num_threads; i++) {
            new (&flags_[i]) Flag;
            new (&threads_[i]) PerThread;
        }
        flags_[0].flag.store(1);
    }
    void lock(size_t thread_id) override {
        const uint32_t slot = shared_->tail.fetch_add(1) % shared_->size;
        threads_[thread_id].my_index = slot;
        while (flags_[slot].flag.load(kAcquire) == 0) LockSpinHint();
    }
    void unlock(size_t thread_id) override {
        const uint32_t slot = threads_[thread_id].my_index;
        flags_[slot].flag.store(0, kRelaxed);
        flags_[(slot + 1) % shared_->size].flag.store(1, kRelease);
    }
    void destroy() override { region_.free(); }
    std::string name() override { return "reference"; }

private:
    AlignedRegion region_;
    Shared *shared_ = nullptr;
    Flag *flags_ = nullptr;
    PerThread *threads_ = nullptr;
};

// ─── Queue ───────────────────────────────────────────────────────────────────
// A tail and one node per thread, each node on its own lines.
template <class Node>
class TailAndNodes : public virtual SoftwareMutex {
    struct alignas(kLine) Tail {
        std::atomic<Node *> value{nullptr};
    };

public:
    void init(size_t num_threads) override {
        char *base = const_cast<char *>(region_.allocate(sizeof(Tail) + sizeof(Node) * num_threads));
        tail = &(new (base) Tail)->value;
        nodes = reinterpret_cast<Node *>(base + sizeof(Tail));
        for (std::size_t i = 0; i < num_threads; i++) new (&nodes[i]) Node;
    }
    void destroy() override { region_.free(); }
    std::string name() override { return "reference"; }

protected:
    std::atomic<Node *> *tail = nullptr;
    Node *nodes = nullptr;

private:
    AlignedRegion region_;
};

struct LitlMcsNode {
    alignas(kLine) std::atomic<LitlMcsNode *> next{nullptr};
    alignas(kLine) std::atomic<int> spin{0};   // 0 = locked, 1 = go
};
// LiTL mcs.c with the spinlock waiting policy.
class LitlMcs : public TailAndNodes<LitlMcsNode> {
public:
    void lock(size_t thread_id) override {
        LitlMcsNode *me = &nodes[thread_id];
        me->next.store(nullptr, kRelaxed);
        me->spin.store(0, kRelaxed);
        LitlMcsNode *predecessor = tail->exchange(me);
        if (predecessor == nullptr) return;
        predecessor->next.store(me, kRelease);
        while (me->spin.load(kAcquire) == 0) LockSpinHint();
    }
    void unlock(size_t thread_id) override {
        LitlMcsNode *me = &nodes[thread_id];
        if (me->next.load(kAcquire) == nullptr) {
            LitlMcsNode *expected = me;
            if (tail->compare_exchange_strong(expected, nullptr)) return;
            while (me->next.load(kAcquire) == nullptr) LockSpinHint();
        }
        me->next.load(kAcquire)->spin.store(1, kRelease);
    }
};

struct alignas(kLine) SlockMcsNode {
    std::atomic<uint8_t> waiting{0};
    std::atomic<SlockMcsNode *> next{nullptr};
};
// libslock mcs.c, the build without OPTERON_OPTIMIZE: a full barrier before
// the link is published.
class SlockMcs : public TailAndNodes<SlockMcsNode> {
public:
    void lock(size_t thread_id) override {
        SlockMcsNode *me = &nodes[thread_id];
        me->next.store(nullptr, kRelaxed);
        SlockMcsNode *predecessor = tail->exchange(me);
        if (predecessor == nullptr) return;
        me->waiting.store(1, kRelaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        predecessor->next.store(me, kRelease);
        while (me->waiting.load(kAcquire) != 0) LockSpinHint();
    }
    void unlock(size_t thread_id) override {
        SlockMcsNode *me = &nodes[thread_id];
        SlockMcsNode *successor = me->next.load(kAcquire);
        if (successor == nullptr) {
            SlockMcsNode *expected = me;
            if (tail->compare_exchange_strong(expected, nullptr)) return;
            do {
                successor = me->next.load(kAcquire);
                LockSpinHint();
            } while (successor == nullptr);
        }
        successor->waiting.store(0, kRelease);
    }
};

// LiTL clh.c with the spinlock waiting policy: the holder's node is recorded
// in the lock, next to the tail.
class LitlClh : public virtual SoftwareMutex {
    struct alignas(kLine) Node {
        std::atomic<int> spin{0};   // 0 = locked, 1 = go
    };
    struct alignas(kLine) Ends {
        std::atomic<Node *> head{nullptr}, tail{nullptr};
    };
    struct alignas(kLine) Context {
        Node *current = nullptr;
    };

public:
    void init(size_t num_threads) override {
        char *base = const_cast<char *>(region_.allocate(
            sizeof(Ends) + sizeof(Node) * (num_threads + 1) + sizeof(Context) * num_threads));
        ends_ = new (base) Ends;
        Node *nodes = reinterpret_cast<Node *>(base + sizeof(Ends));
        contexts_ = reinterpret_cast<Context *>(nodes + num_threads + 1);
        for (std::size_t i = 0; i <= num_threads; i++) new (&nodes[i]) Node;
        for (std::size_t i = 0; i < num_threads; i++) (new (&contexts_[i]) Context)->current = &nodes[i];
        nodes[num_threads].spin.store(1);   // LiTL's dummy node: the lock starts free
        ends_->head.store(&nodes[num_threads]);
        ends_->tail.store(&nodes[num_threads]);
    }
    void lock(size_t thread_id) override {
        Context &me = contexts_[thread_id];
        Node *mine = me.current;
        mine->spin.store(0, kRelaxed);
        Node *predecessor = ends_->tail.exchange(mine);
        while (predecessor->spin.load(kAcquire) == 0) LockSpinHint();
        ends_->head.store(mine, kRelaxed);
        me.current = predecessor;
    }
    void unlock(size_t) override { ends_->head.load(kRelaxed)->spin.store(1, kRelease); }
    void destroy() override { region_.free(); }
    std::string name() override { return "reference"; }

private:
    AlignedRegion region_;
    Ends *ends_ = nullptr;
    Context *contexts_ = nullptr;
};

// ─── Hierarchical ────────────────────────────────────────────────────────────
// LiTL hmcs.c: two levels, 100 hand-offs inside a cluster.
class LitlHmcs : public virtual SoftwareMutex {
    static constexpr uint64_t kThreshold = 100, kUnlocked = 0, kLocked = 1, kCohortStart = 1,
                              kAcquireParent = UINT64_MAX - 1, kWait = UINT64_MAX;
    struct Local;
    struct QNode {
        alignas(kLine) std::atomic<QNode *> next{nullptr};
        alignas(kLine) std::atomic<uint64_t> status{0};
        alignas(kLine) Local *last_local = nullptr;
    };
    struct Local {
        alignas(kLine) Local *parent = nullptr;
        std::atomic<QNode *> tail{nullptr};
        QNode node;
    };

public:
    void init(size_t num_threads) override {
        clusters_ = ClusterMap::get(lock_clusters::Kind::Numa).clusters(num_threads);
        char *base = const_cast<char *>(region_.allocate(sizeof(Local) * (clusters_ + 1) + sizeof(QNode) * num_threads));
        locals_ = reinterpret_cast<Local *>(base);      // [0] is the global level
        for (unsigned i = 0; i <= clusters_; i++) new (&locals_[i]) Local;
        for (unsigned i = 1; i <= clusters_; i++) locals_[i].parent = &locals_[0];
        contexts_ = reinterpret_cast<QNode *>(locals_ + clusters_ + 1);
        for (std::size_t i = 0; i < num_threads; i++) new (&contexts_[i]) QNode;
        cluster_of_ = std::vector<NumaThreadCluster>(num_threads);
    }
    void lock(size_t thread_id) override {
        QNode *me = &contexts_[thread_id];
        Local *local = &locals_[1 + cluster_of_[thread_id].get(thread_id, clusters_)];
        me->last_local = local;
        me->next.store(nullptr, kRelaxed);
        me->status.store(kWait, kRelaxed);
        QNode *predecessor = local->tail.exchange(me);
        if (predecessor != nullptr) {
            predecessor->next.store(me, kRelease);
            uint64_t status;
            while ((status = me->status.load(kAcquire)) == kWait) LockSpinHint();
            if (status < kAcquireParent) return;
        }
        me->status.store(kCohortStart, kRelaxed);

        Local *global = local->parent;
        QNode *node = &local->node;
        node->next.store(nullptr, kRelaxed);
        node->status.store(kLocked, kRelaxed);
        predecessor = global->tail.exchange(node);
        if (predecessor == nullptr) {
            node->status.store(kUnlocked, kRelaxed);
            return;
        }
        predecessor->next.store(node, kRelease);
        while (node->status.load(kAcquire) == kLocked) LockSpinHint();
    }
    void unlock(size_t thread_id) override {
        QNode *me = &contexts_[thread_id];
        Local *local = me->last_local;
        const uint64_t count = me->status.load(kRelaxed);
        if (count != kThreshold) {
            if (QNode *successor = me->next.load(kAcquire)) {
                successor->status.store(count + 1, kRelease);
                return;
            }
        }
        pass(local->parent, &local->node, kUnlocked);
        pass(local, me, kAcquireParent);
    }
    void destroy() override { region_.free(); }
    std::string name() override { return "reference"; }

private:
    static void pass(Local *level, QNode *me, uint64_t value) {
        if (me->next.load(kAcquire) == nullptr) {
            QNode *expected = me;
            if (level->tail.compare_exchange_strong(expected, nullptr)) return;
            while (me->next.load(kAcquire) == nullptr) LockSpinHint();
        }
        me->next.load(kAcquire)->status.store(value, kRelease);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    AlignedRegion region_;
    unsigned clusters_ = 0;
    Local *locals_ = nullptr;
    QNode *contexts_ = nullptr;
    std::vector<NumaThreadCluster> cluster_of_;
};

// LiTL cptltkt.c: C-PTL-TKT, a batch of 100.
class LitlCptltkt : public virtual SoftwareMutex {
    struct Local {
        alignas(kLine) std::atomic<uint32_t> grant{0};
        std::atomic<uint32_t> request{0};
        alignas(kLine) uint32_t top_grant = 0;
        int32_t batch_count = 0;
    };
    struct alignas(kLine) Slot {
        std::atomic<uint32_t> grant{0};
    };
    struct alignas(kLine) Top {
        std::atomic<uint32_t> request{0};
        uint32_t owner_ticket = 0;
    };
    struct alignas(kLine) Home {
        Local *top_home = nullptr;
    };

public:
    void init(size_t num_threads) override {
        clusters_ = ClusterMap::get(lock_clusters::Kind::Numa).clusters(num_threads);
        char *base = const_cast<char *>(region_.allocate(
            sizeof(Top) + sizeof(Home) + (sizeof(Slot) + sizeof(Local)) * clusters_));
        top_ = new (base) Top;
        home_ = new (base + sizeof(Top)) Home;
        slots_ = reinterpret_cast<Slot *>(base + sizeof(Top) + sizeof(Home));
        locals_ = reinterpret_cast<Local *>(slots_ + clusters_);
        for (unsigned i = 0; i < clusters_; i++) {
            new (&slots_[i]) Slot;
            new (&locals_[i]) Local;
        }
        cluster_of_ = std::vector<NumaThreadCluster>(num_threads);
    }
    void lock(size_t thread_id) override {
        Local *local = &locals_[cluster_of_[thread_id].get(thread_id, clusters_)];
        uint32_t ticket = local->request.fetch_add(1);
        while (local->grant.load(kAcquire) != ticket) LockSpinHint();
        if (local->top_grant) {
            local->top_grant = 0;
            return;
        }
        ticket = top_->request.fetch_add(1);
        while (slots_[ticket % clusters_].grant.load(kAcquire) != ticket) LockSpinHint();
        top_->owner_ticket = ticket;
        home_->top_home = local;
    }
    void unlock(size_t) override {
        Local *local = home_->top_home;
        const uint32_t grant = local->grant.load(kRelaxed) + 1;
        if (local->request.load(kRelaxed) != grant) {
            local->batch_count--;
            if (local->batch_count >= 0) {
                local->top_grant = 1;
                local->grant.store(grant, kRelease);
                return;
            }
            local->batch_count = 100;
        }
        const uint32_t next = top_->owner_ticket + 1;
        slots_[next % clusters_].grant.store(next, kRelease);
        local->grant.store(grant, kRelease);
    }
    void destroy() override { region_.free(); }
    std::string name() override { return "reference"; }

private:
    AlignedRegion region_;
    unsigned clusters_ = 0;
    Top *top_ = nullptr;
    Home *home_ = nullptr;
    Slot *slots_ = nullptr;
    Local *locals_ = nullptr;
    std::vector<NumaThreadCluster> cluster_of_;
};

}  // namespace variants::reference

#endif  // LOCK_VARIANTS_REFERENCE_PORTS_HPP
