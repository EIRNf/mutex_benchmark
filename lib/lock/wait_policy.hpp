#ifndef LOCK_WAIT_POLICY_HPP
#define LOCK_WAIT_POLICY_HPP

#pragma once

#include <sched.h>

#include "lock.hpp"

// How a waiting thread waits (LOCK_PERFORMANCE_PLAN.md, Phases 3 and 4).
//
// A policy object lives for one wait:
//
//     Wait w;
//     while (condition) w.pause();
//
// so any state it keeps (a spin count) belongs to that wait alone, never to
// the lock or the process. After a store that may let waiters through, a
// lock calls Wait::notify(address); that is a no-op for every policy here,
// and is where a blocking policy will wake sleepers.
//
// Every policy only reads the lock's memory: none uses atomic
// read-modify-write, so software locks stay RMW-free whatever they wait with.
// Phase 4 measures the candidates; until then each lock keeps the waiting it
// had before consolidation, so results stay comparable.
namespace lockwait {

// Re-read and nothing else.
struct Spin {
    void pause() {}
    static void notify(const volatile void*) {}
    static constexpr const char* kName = "spin";
};

// A spin hint (`pause` on x86, `yield` on arm64) on every check.
struct Hint {
    void pause() { LockSpinHint(); }
    static void notify(const volatile void*) {}
    static constexpr const char* kName = "pause";
};

// A spin hint, and sched_yield() every K checks. K = 1024 is what the
// LockSpinWait macro does.
template <unsigned K>
struct YieldEvery {
    static_assert(K > 0, "K must be positive");
    unsigned spins = 0;
    void pause() {
        if (++spins % K == 0) {
            sched_yield();
        } else {
            LockSpinHint();
        }
    }
    static void notify(const volatile void*) {}
    static constexpr const char* kName = "yield-K";
};

using SpinThenYield = YieldEvery<1024>;

// sched_yield() on every check.
struct Yield {
    void pause() { sched_yield(); }
    static void notify(const volatile void*) {}
    static constexpr const char* kName = "yield";
};

}  // namespace lockwait

#endif  // LOCK_WAIT_POLICY_HPP
