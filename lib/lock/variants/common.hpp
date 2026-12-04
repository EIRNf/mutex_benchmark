#ifndef LOCK_VARIANTS_COMMON_HPP
#define LOCK_VARIANTS_COMMON_HPP

#pragma once

// Helpers for the lock variants (LOCK_ALIGNMENT_PLAN.md).
//
// A variant is a copy of one of our locks with one choice switched to what a
// reference implementation does, or a port of the reference itself. Variants
// exist to be measured: they are compiled only with -Dinc_variants, and a
// change that wins moves into the lock it came from.
//
// Names: "<lock>+<choice>" (mcs+relaxed) is compared with <lock>; a port is
// "ref_<library>_<lock>" (ref_litl_mcs).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <new>
#include <string>

#include <sched.h>

#include "../lock.hpp"
#include "../wait_policy.hpp"
#include "../../utils/cxl_utils.hpp"
#include "../../utils/region_layout.hpp"

namespace variants {

constexpr std::size_t kLine = std::hardware_destructive_interference_size;

// A string as a template argument, so a variant's registered name is part of
// its type and needs no member.
template <std::size_t N>
struct FixedString {
    char text[N]{};
    constexpr FixedString(const char (&s)[N]) {
        for (std::size_t i = 0; i < N; i++) text[i] = s[i];
    }
};

// `Lock` under a registered name.
template <FixedString kName, class Lock>
class Named : public Lock {
public:
    std::string name() override { return kName.text; }
};

// One ALLOCATE region whose start is cache-line aligned. ALLOCATE is malloc
// in the DRAM build (16-byte aligned), which lets a lock's first and last
// lines be shared with unrelated heap data. In the hardware_cxl build it is
// page aligned already and this changes nothing.
class AlignedRegion {
public:
    volatile char *allocate(std::size_t size) {
        raw_size_ = size + 2 * kLine;   // the last line is ours alone too
        raw_ = (volatile char *)ALLOCATE(raw_size_);
        if (raw_ == nullptr) throw std::bad_alloc();
        auto address = reinterpret_cast<std::uintptr_t>(raw_);
        return raw_ + ((kLine - address % kLine) % kLine);
    }
    void free() {
        if (raw_ != nullptr) FREE((void *)raw_, raw_size_);
        raw_ = nullptr;
    }

private:
    volatile char *raw_ = nullptr;
    std::size_t raw_size_ = 0;
};

// Ask for a line in exclusive state before reading it, as libslock's and
// LiTL's PREFETCHW does.
inline void prefetch_for_write(const volatile void *address) {
#if defined(__x86_64__)
    __asm__ __volatile__("prefetchw %0" ::"m"(*(const volatile char *)address));
#elif defined(__aarch64__)
    __asm__ __volatile__("prfm pstl1keep, %0" ::"Q"(*(const volatile char *)address));
#else
    __builtin_prefetch((const void *)address, 1, 3);
#endif
}

// ─── Delays in nanoseconds ───────────────────────────────────────────────────
// The references count back-off in spin hints or NOPs, whose length differs
// between CPUs by a factor of 100. Ours are set in ns and turned into hints
// with a rate measured once per process, in init() (never in lock()).
inline double measure_hints_per_ns() {
    constexpr int kHints = 20000;
    double best_ns = 1e30;
    for (int trial = 0; trial < 5; trial++) {
        auto begin = std::chrono::steady_clock::now();
        for (int i = 0; i < kHints; i++) LockSpinHint();
        auto end = std::chrono::steady_clock::now();
        best_ns = std::min(best_ns, std::chrono::duration<double, std::nano>(end - begin).count());
    }
    return kHints / std::max(best_ns, 1.0);
}
inline unsigned hints_for_ns(double ns) {
    static const double per_ns = measure_hints_per_ns();
    return static_cast<unsigned>(std::max(1.0, ns * per_ns));
}
inline void hints(unsigned count) {
    for (unsigned i = 0; i < count; i++) LockSpinHint();
}

// LockSpinWait with its yield set in time. LockSpinWait yields after 1024
// hints: about 1 us on an M1, and longer where the hint is slow (x86 `pause`).
// Too short a time makes a FIFO lock's waiters yield while cores are free; never
// yielding lets it collapse when threads outnumber cores.
class YieldAfter {
public:
    explicit YieldAfter(unsigned hints) : limit_(hints) {}
    void pause() {
        if (++count_ < limit_) {
            LockSpinHint();
        } else {
            count_ = 0;
            sched_yield();
        }
    }

private:
    unsigned limit_, count_ = 0;
};

}  // namespace variants

#endif  // LOCK_VARIANTS_COMMON_HPP
