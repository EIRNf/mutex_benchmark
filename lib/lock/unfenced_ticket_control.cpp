#ifndef LOCK_UNFENCED_TICKET_CONTROL_CPP
#define LOCK_UNFENCED_TICKET_CONTROL_CPP

#include "lock.hpp"
#include <atomic>
#include <string>

// Positive control for the fence-free correctness check (Phase 2 of
// LOCK_PERFORMANCE_PLAN.md). NOT A USABLE LOCK.
//
// A ticket lock whose handoff has no ordering at all: tickets come from a
// relaxed fetch-add, and waiting and releasing are plain loads and stores
// with no fences. Mutual exclusion holds (one ticket is served at a time),
// but nothing orders the critical section's accesses against the handoff:
// on a weakly ordered CPU (arm64) the next holder can read data from before
// the previous holder's writes, which the max benchmark reports as lost
// updates. x86 orders these accesses itself, so there it passes. It shows
// whether the check can see a lock that is missing its acquire and release
// fences; if it passes on arm64, the check is too weak to trust.
class UnfencedTicketControl : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        (void)num_threads;
        next_ticket_.store(0, std::memory_order_relaxed);
        now_serving_ = 0;
    }

    void lock(size_t thread_id) override {
        (void)thread_id;
        size_t mine = next_ticket_.fetch_add(1, std::memory_order_relaxed);
        while (now_serving_ != mine) {
            LockSpinHint();
        }
        // Deliberately no acquire fence.
    }

    void unlock(size_t thread_id) override {
        (void)thread_id;
        // Deliberately no release fence; only the holder writes now_serving_.
        now_serving_ = now_serving_ + 1;
    }

    void destroy() override {}

    std::string name() override {
        return "unfenced_ticket";
    }

private:
    std::atomic<size_t> next_ticket_{0};
    alignas(64) volatile size_t now_serving_ = 0;
};

#endif // LOCK_UNFENCED_TICKET_CONTROL_CPP
