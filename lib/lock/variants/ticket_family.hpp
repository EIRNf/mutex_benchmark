#ifndef LOCK_VARIANTS_TICKET_FAMILY_HPP
#define LOCK_VARIANTS_TICKET_FAMILY_HPP

#pragma once

// The ticket lock with one choice changed at a time (LOCK_ALIGNMENT_PLAN.md,
// R3). TicketNow is the registered `ticket`: a 64-bit counter pair, side by
// side in whatever memory ALLOCATE returns, released with a fetch-add.

#include "common.hpp"

namespace variants {

struct TicketNow {
    using Counter = std::size_t;
    static constexpr bool kStoreRelease = false;  // unlock: plain store, not fetch-add
    enum Layout { kAsAllocated, kOneLine, kTwoLines };
    static constexpr Layout kLayout = kAsAllocated;
    static constexpr unsigned kNsPerPlace = 0;    // > 0: wait in proportion to the distance
    static constexpr bool kYield = true;          // LockSpinWait's yield every 1024 checks
    static constexpr unsigned kYieldNs = 0;       // > 0: yield after this long instead
};
// Only the holder writes now_serving, so it needs no atomic add (LiTL,
// libslock, concurrent-locking).
struct TicketStore : TicketNow { static constexpr bool kStoreRelease = true; };
// Both counters on one line that nothing else is on (LiTL, libslock).
struct TicketLine : TicketNow { static constexpr Layout kLayout = kOneLine; };
// One line each: arrivals do not disturb the waiters (concurrent-locking).
struct TicketSplit : TicketNow { static constexpr Layout kLayout = kTwoLines; };
// 32-bit counters, for an 8-byte lock that a 64-bit CAS could try-lock (LiTL,
// libslock). That try-lock is not built here: it belongs to the native
// try-lock proposal.
struct Ticket32 : TicketNow { using Counter = uint32_t; };
// Spin hint only (LiTL, concurrent-locking).
struct TicketNoYield : TicketNow { static constexpr bool kYield = false; };
// Yield after kNs of waiting, not after 1024 hints (see YieldAfter).
template <unsigned kNs>
struct TicketYieldAfter : TicketNow { static constexpr unsigned kYieldNs = kNs; };
// Wait kNs for each thread ahead (libslock, LiTL's ticketepfl); the next in
// line only hints. More than 20 behind, it yields as well, as they do.
template <unsigned kNs>
struct TicketProportional : TicketNow { static constexpr unsigned kNsPerPlace = kNs; };

template <class Choice>
class TicketVariant : public virtual SoftwareMutex {
public:
    using Counter = typename Choice::Counter;

    void init(size_t num_threads) override {
        (void)num_threads;
        if constexpr (Choice::kNsPerPlace > 0) hints_per_place_ = hints_for_ns(Choice::kNsPerPlace);
        if constexpr (Choice::kYieldNs > 0) yield_hints_ = hints_for_ns(Choice::kYieldNs);
        constexpr std::size_t kGap = Choice::kLayout == Choice::kTwoLines ? kLine : sizeof(Counter);
        std::size_t size = kGap + sizeof(Counter);
        if constexpr (Choice::kLayout == Choice::kAsAllocated) {
            plain_size_ = size;
            plain_ = (volatile char *)ALLOCATE(size);
            if (plain_ == nullptr) throw std::bad_alloc();
            place(plain_, kGap);
        } else {
            place(aligned_.allocate(size), kGap);
        }
    }

    void lock(size_t thread_id) override {
        (void)thread_id;
        const Counter mine = next_ticket_->fetch_add(1, std::memory_order_relaxed);
        if constexpr (Choice::kNsPerPlace > 0) {
            while (true) {
                const Counter serving = now_serving_->load(std::memory_order_acquire);
                if (serving == mine) return;
                const Counter ahead = mine - serving;
                if (ahead > 1) hints(static_cast<unsigned>(ahead - 1) * hints_per_place_);
                else LockSpinHint();
                if (ahead > 20) sched_yield();
            }
        } else if constexpr (Choice::kYieldNs > 0) {
            YieldAfter wait(yield_hints_);
            while (now_serving_->load(std::memory_order_acquire) != mine) wait.pause();
        } else {
            unsigned spins = 0;
            while (now_serving_->load(std::memory_order_acquire) != mine) {
                if constexpr (Choice::kYield) LockSpinWait(spins);
                else LockSpinHint();
            }
        }
    }

    void unlock(size_t thread_id) override {
        (void)thread_id;
        if constexpr (Choice::kStoreRelease) {
            now_serving_->store(now_serving_->load(std::memory_order_relaxed) + 1, std::memory_order_release);
        } else {
            now_serving_->fetch_add(1, std::memory_order_release);
        }
    }

    void destroy() override {
        if (plain_ != nullptr) FREE((void *)plain_, plain_size_);
        plain_ = nullptr;
        aligned_.free();
    }

    std::string name() override { return "ticket"; }

private:
    void place(volatile char *base, std::size_t gap) {
        next_ticket_ = new ((void *)base) std::atomic<Counter>{0};
        now_serving_ = new ((void *)(base + gap)) std::atomic<Counter>{0};
    }

    std::atomic<Counter> *next_ticket_ = nullptr;
    std::atomic<Counter> *now_serving_ = nullptr;
    unsigned hints_per_place_ = 1;
    unsigned yield_hints_ = 1;
    volatile char *plain_ = nullptr;
    std::size_t plain_size_ = 0;
    AlignedRegion aligned_;
};

}  // namespace variants

#endif  // LOCK_VARIANTS_TICKET_FAMILY_HPP
