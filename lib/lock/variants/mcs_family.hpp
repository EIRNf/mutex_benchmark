#ifndef LOCK_VARIANTS_MCS_FAMILY_HPP
#define LOCK_VARIANTS_MCS_FAMILY_HPP

#pragma once

// The MCS lock with one choice changed at a time (LOCK_ALIGNMENT_PLAN.md,
// R4). McsNow is the registered `mcs`.

#include <cstdlib>
#include <cstring>

#include "common.hpp"

#if defined(hardware_cxl)
#include <sched.h>
#endif

namespace variants {

struct McsNow {
    static constexpr bool kRelaxed = false;     // next: release/acquire, not seq_cst
    static constexpr bool kReadOnce = false;    // unlock reads `next` once, not three times, when a successor is linked
    static constexpr bool kFlagFirst = false;   // `locked` is set before the exchange
    static constexpr bool kTwoLines = false;    // `next` and `locked` on separate lines
    static constexpr bool kLocalNodes = false;  // nodes in DRAM, only the tail in the region
    enum Waiting { kSpinThenYield, kHint, kPrefetched };
    static constexpr Waiting kWaiting = kSpinThenYield;
    static constexpr unsigned kYieldNs = 0;     // > 0: yield after this long, not after 1024 hints
};
// seq_cst stores are an xchg on x86, so `mcs` runs three in a contended lock()
// where one is needed. The successor's store to our `next` is a release and
// our read of it in unlock() an acquire: that puts our `locked = false` after
// the successor's own `locked = true`. LiTL, concurrent-locking.
struct McsRelaxed : McsNow { static constexpr bool kRelaxed = true; };
// concurrent-locking (default build), libslock; Scott's book, Fig. 4.8.
struct McsOnce : McsNow { static constexpr bool kReadOnce = true; };
// LiTL; concurrent-locking's default build.
struct McsFlagFirst : McsNow { static constexpr bool kFlagFirst = true; };
// LiTL: a successor linking in does not take the line we spin on.
struct McsTwoLines : McsNow { static constexpr bool kTwoLines = true; };
// LiTL, concurrent-locking: a hint on every check, never a yield.
struct McsHint : McsNow { static constexpr Waiting kWaiting = kHint; };
// libslock's Opteron build, LiTL's mcsepfl: prefetchw and 24 hints per check.
struct McsPrefetched : McsNow { static constexpr Waiting kWaiting = kPrefetched; };
// Yield after kNs of waiting, not after 1024 hints (see YieldAfter).
template <unsigned kNs>
struct McsYieldAfter : McsNow { static constexpr unsigned kYieldNs = kNs; };
// Every choice that removes work from the uncontended and hand-off paths.
struct McsLean : McsNow {
    static constexpr bool kRelaxed = true;
    static constexpr bool kReadOnce = true;
};

// ─── mcs+localnodes: the CXL question ────────────────────────────────────────
//
// WHAT. The queue nodes are in ordinary DRAM and only the tail is in the
// lock's ALLOCATE region. In a hardware_cxl build under placement = "locks",
// `mcs` has both on the CXL node.
//
// WHY. In the reference libraries a queue node belongs to the thread (its
// stack, or a heap context), so it is in DRAM wherever the lock is. A contended
// MCS hand-off writes only nodes; the tail is touched on arrival and by a
// release that finds no successor. So with this variant the hand-off should
// not depend on where the lock's memory is, and the difference to `mcs` under
// placement = "locks" is what CXL-resident queue nodes cost.
//
// WHERE THE NODES GO, exactly:
//   - DRAM build: aligned_alloc. `mcs` uses malloc there, so the two should
//     tie; the only difference is the alignment.
//   - hardware_cxl build: mmap + mbind to the NUMA node of the CPU that runs
//     init(), which has CPUs and so is not the CXL expander. Binding, because
//     default placement may fall over to the CXL node when DRAM is full (the
//     host had 50-70 MB free on node 0 in some runs). An impossible binding
//     aborts, like ALLOCATE. With MUTEX_BENCH_PLACEMENT=1 both areas are
//     reported: "cxl-region" for the tail and "mcs-local-nodes" for the nodes.
//
// LIMITS. A measuring instrument, not a default:
//   - Only for threads of one host. Another host sharing the CXL memory cannot
//     reach these nodes, and the tail would give it a pointer it cannot use.
//   - On a machine with several CPU sockets the nodes all follow init()'s
//     socket, not each thread's own.
//   - The preload shim's co-located storage does not hold them.
// `mcs_local` (retired 2026-11-29) had the same idea, but failed fence-free
// and shared its state between instances. This one is per instance and has
// `mcs`'s ordering.
struct McsLocalNodes : McsNow { static constexpr bool kLocalNodes = true; };

class LocalNodes {
public:
    void *allocate(std::size_t size) {
#if defined(hardware_cxl)
        size_ = size;
        int cpu = sched_getcpu();
        int node = cpu >= 0 ? numa_node_of_cpu(cpu) : -1;
        if (node < 0) cxl_hardware_fail("mcs+localnodes: cannot tell this CPU's NUMA node");
        void *memory = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory == MAP_FAILED) cxl_hardware_fail("mcs+localnodes: mmap failed", errno);
        struct bitmask *mask = cxl_hardware_node_mask(node);
        if (mbind(memory, size, MPOL_BIND, mask->maskp, mask->size, 0) != 0) {
            cxl_hardware_fail("mcs+localnodes: mbind failed", errno);
        }
        numa_bitmask_free(mask);
        cxl_hardware_report_placement(memory, size, node, "mcs-local-nodes", __LINE__);
        memory_ = memory;
#else
        memory_ = std::aligned_alloc(kLine, (size + kLine - 1) / kLine * kLine);
        if (memory_ == nullptr) throw std::bad_alloc();
#endif
        return memory_;
    }
    void free() {
        if (memory_ == nullptr) return;
#if defined(hardware_cxl)
        munmap(memory_, size_);
#else
        std::free(memory_);
#endif
        memory_ = nullptr;
    }

private:
    void *memory_ = nullptr;
#if defined(hardware_cxl)
    std::size_t size_ = 0;
#endif
};

template <class Choice>
class McsVariant : public virtual SoftwareMutex {
    static constexpr std::memory_order kLoadNext = Choice::kRelaxed ? std::memory_order_acquire : std::memory_order_seq_cst;
    static constexpr std::memory_order kLinkNext = Choice::kRelaxed ? std::memory_order_release : std::memory_order_seq_cst;
    static constexpr std::memory_order kClearNext = Choice::kRelaxed ? std::memory_order_relaxed : std::memory_order_seq_cst;
    static constexpr std::memory_order kCas = Choice::kRelaxed ? std::memory_order_release : std::memory_order_seq_cst;
    static constexpr std::memory_order kCasFail = Choice::kRelaxed ? std::memory_order_relaxed : std::memory_order_seq_cst;

    struct CompactNode {
        std::atomic<CompactNode *> next;
        std::atomic<bool> locked;
    };
    struct WideNode {
        std::atomic<WideNode *> next;
        alignas(kLine) std::atomic<bool> locked;
    };
    using Node = std::conditional_t<Choice::kTwoLines, WideNode, CompactNode>;
    static constexpr std::size_t kStride = Choice::kTwoLines ? 2 * kLine : kLine;

public:
    void init(size_t num_threads) override {
        if constexpr (Choice::kYieldNs > 0) yield_hints_ = hints_for_ns(Choice::kYieldNs);
        const std::size_t nodes_size = kStride * num_threads;
        const std::size_t tail_size = sizeof(std::atomic<Node *>);
        if constexpr (Choice::kLocalNodes) {
            region_size_ = tail_size;
            nodes_ = (char *)local_.allocate(nodes_size);
        } else {
            // WideNode is over-aligned, so its nodes start on a line.
            region_size_ = nodes_size + tail_size + (Choice::kTwoLines ? kLine : 0);
        }
        region_ = (volatile char *)ALLOCATE(region_size_);
        if (region_ == nullptr) throw std::bad_alloc();
        char *base = const_cast<char *>(region_);
        if constexpr (Choice::kLocalNodes) {
            tail_ = new (base) std::atomic<Node *>{nullptr};
        } else {
            if constexpr (Choice::kTwoLines) {
                base += (kLine - reinterpret_cast<std::uintptr_t>(base) % kLine) % kLine;
            }
            nodes_ = base;
            tail_ = new (base + nodes_size) std::atomic<Node *>{nullptr};
        }
        for (std::size_t i = 0; i < num_threads; i++) new (node(i)) Node{};
    }

    void lock(size_t thread_id) override {
        Node *mine = node(thread_id);
        mine->next.store(nullptr, kClearNext);
        if constexpr (Choice::kFlagFirst) mine->locked.store(true, std::memory_order_relaxed);
        Node *predecessor = tail_->exchange(mine, std::memory_order_acq_rel);
        if (predecessor == nullptr) return;
        if constexpr (!Choice::kFlagFirst) mine->locked.store(true, std::memory_order_relaxed);
        predecessor->next.store(mine, kLinkNext);
        unsigned spins = 0;
        if constexpr (Choice::kWaiting == Choice::kPrefetched) prefetch_for_write(&mine->locked);
        YieldAfter timed(yield_hints_);
        while (mine->locked.load(std::memory_order_acquire)) {
            if constexpr (Choice::kYieldNs > 0) {
                timed.pause();
            } else if constexpr (Choice::kWaiting == Choice::kSpinThenYield) {
                LockSpinWait(spins);
            } else if constexpr (Choice::kWaiting == Choice::kHint) {
                LockSpinHint();
            } else {
                hints(24);
                prefetch_for_write(&mine->locked);
            }
        }
    }

    void unlock(size_t thread_id) override {
        Node *mine = node(thread_id);
        Node *successor = mine->next.load(kLoadNext);
        if (successor == nullptr) {
            Node *expected = mine;
            if (tail_->compare_exchange_strong(expected, nullptr, kCas, kCasFail)) return;
        }
        unsigned spins = 0;
        auto wait = [&] {
            if constexpr (Choice::kWaiting == Choice::kSpinThenYield) LockSpinWait(spins);
            else LockSpinHint();
        };
        if constexpr (Choice::kReadOnce) {
            while (successor == nullptr) {
                wait();
                successor = mine->next.load(kLoadNext);
            }
        } else {   // as `mcs`: three reads when a successor was there all along
            while (mine->next.load(kLoadNext) == nullptr) wait();
            successor = mine->next.load(kLoadNext);
        }
        successor->locked.store(false, std::memory_order_release);
    }

    void destroy() override {
        if (region_ != nullptr) FREE((void *)region_, region_size_);
        region_ = nullptr;
        local_.free();
    }

    std::string name() override { return "mcs"; }

private:
    Node *node(std::size_t thread_id) const { return reinterpret_cast<Node *>(nodes_ + kStride * thread_id); }

    volatile char *region_ = nullptr;
    std::size_t region_size_ = 0;
    char *nodes_ = nullptr;
    std::atomic<Node *> *tail_ = nullptr;
    unsigned yield_hints_ = 1;
    LocalNodes local_;
};

}  // namespace variants

#endif  // LOCK_VARIANTS_MCS_FAMILY_HPP
