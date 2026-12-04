#ifndef LOCK_VARIANTS_TAS_FAMILY_HPP
#define LOCK_VARIANTS_TAS_FAMILY_HPP

#pragma once

// One lock for the whole spin family (LOCK_ALIGNMENT_PLAN.md, R2). Four
// choices, each a template parameter:
//
//   Test     TestAndSet        every attempt is the atomic operation
//            TestTestAndSet    read until the lock looks free, then attempt
//   Take     Exchange, StrongCas, WeakCas, PrefetchedExchange
//   BackOff  how to wait. Two calls, because the references differ in where
//            they wait:  busy()  the lock looked taken (TestTestAndSet only)
//                        lost()  the attempt failed
//   Place    InObject          the flag is in the lock object, after its vptr
//            OwnLine           the flag has a cache line of its own in an
//                              ALLOCATE region
//
// The flag is one byte and is released by a plain store. Unfair, like every
// lock of the family.

#include "common.hpp"

namespace variants {

struct TestAndSet     { static constexpr bool kReadFirst = false; };
struct TestTestAndSet { static constexpr bool kReadFirst = true; };

struct Exchange {
    static bool take(std::atomic<bool> &flag) { return !flag.exchange(true, std::memory_order_acquire); }
};
struct PrefetchedExchange {
    static bool take(std::atomic<bool> &flag) {
        prefetch_for_write(&flag);
        return Exchange::take(flag);
    }
};
struct WeakCas {
    static bool take(std::atomic<bool> &flag) {
        bool expected = false;
        return flag.compare_exchange_weak(expected, true, std::memory_order_acquire, std::memory_order_relaxed);
    }
};

// ─── Back-off ────────────────────────────────────────────────────────────────
// A back-off object lives for one lock() call. prepare() runs once per
// init(), before any thread waits.

// hard_spin.
struct NoBackOff {
    explicit NoBackOff(std::size_t) {}
    static void prepare() {}
    void busy() {}
    void lost() {}
};

// ttas: a spin hint while the lock looks taken.
struct HintWhileBusy : NoBackOff {
    using NoBackOff::NoBackOff;
    void busy() { LockSpinHint(); }
};

// cxl_fast_exp (K = 64): a hint, and a yield every K failed attempts.
template <unsigned K>
struct HintThenYield : NoBackOff {
    using NoBackOff::NoBackOff;
    uint64_t failed = 0;
    void lost() {
        ++failed;
        if ((failed & (K - 1)) == 0) sched_yield();
        else LockSpinHint();
    }
};

// SpinLock, the waker lock of the *_cas elevators.
struct YieldEachTime : NoBackOff {
    using NoBackOff::NoBackOff;
    void lost() { sched_yield(); }
};

// exp_spin: busy loops of 1, 2, ... 64 iterations, then a yield every time.
struct SevenLoopsThenYield : NoBackOff {
    using NoBackOff::NoBackOff;
    std::size_t attempts = 0;
    void lost() {
        if (attempts < 7) {
            volatile int i;
            for (i = 0; i != 1 << attempts; i += 1);
        } else {
            std::this_thread::yield();
        }
        attempts++;
    }
};

// Capped exponential back-off in ns, held at the cap. Never yields.
// It waits where the lock's Test looks: in lost() for TestAndSet, and in
// busy() for TestTestAndSet, as LiTL's backoff.c (a thread that loses the race
// goes back to reading).
template <unsigned kCapNs, bool kWhileBusy>
struct Exponential {
    static constexpr unsigned kStartNs = 50;
    static inline unsigned start = 1, cap = 1;   // in hints; constants after prepare()
    static void prepare() {
        start = hints_for_ns(kStartNs);
        cap = hints_for_ns(kCapNs);
    }
    unsigned delay = start;
    explicit Exponential(std::size_t) {}
    void wait() {
        hints(delay);
        delay = std::min(2 * delay, cap);
    }
    void busy() { if constexpr (kWhileBusy) wait(); }
    void lost() { if constexpr (!kWhileBusy) wait(); }
};

// A random delay below a limit that doubles with each lost race (the idea of
// libslock's ttas.c; here the limit starts over at each lock()).
template <unsigned kCapNs>
struct RandomWhenLost {
    static inline unsigned start = 1, cap = 1;
    static void prepare() {
        start = hints_for_ns(50);
        cap = hints_for_ns(kCapNs);
    }
    uint64_t state;
    unsigned limit = start;
    explicit RandomWhenLost(std::size_t thread_id)
        : state((thread_id + 1) * 0x9E3779B97F4A7C15ull) {}
    void busy() { LockSpinHint(); }
    void lost() {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        hints(static_cast<unsigned>((state * 0x2545F4914F6CDD1Dull) >> 33) % limit + 1);
        limit = std::min(2 * limit, cap);
    }
};

// The back-off concurrent-locking describes for its spin lock: 64 hints,
// doubling to 65,536, then 64 again, after every failed look or attempt.
// Written from that description (it has no licence to copy under).
struct RestartingExponential {
    static constexpr unsigned kStart = 64, kEnd = 64 * 1024;
    static void prepare() {}
    unsigned delay = kStart;
    explicit RestartingExponential(std::size_t) {}
    void busy() {
        hints(delay);
        delay = 2 * delay > kEnd ? kStart : 2 * delay;
    }
    void lost() { busy(); }
};

// ─── Where the flag is ───────────────────────────────────────────────────────
struct InObject {
    std::atomic<bool> flag{false};
    std::atomic<bool> &get() { return flag; }
    void allocate() {}
    void release() {}
};
struct OwnLine {
    AlignedRegion region;
    std::atomic<bool> *flag = nullptr;
    std::atomic<bool> &get() { return *flag; }
    void allocate() { flag = new ((void *)region.allocate(sizeof(*flag))) std::atomic<bool>{false}; }
    void release() { region.free(); }
};
// cxl_fast_exp: a region of one byte, aligned as ALLOCATE returns it.
struct OwnRegion {
    std::atomic<bool> *flag = nullptr;
    std::atomic<bool> &get() { return *flag; }
    void allocate() {
        void *memory = ALLOCATE(sizeof(*flag));
        if (memory == nullptr) throw std::bad_alloc();
        flag = new (memory) std::atomic<bool>{false};
    }
    void release() {
        if (flag != nullptr) FREE(flag, sizeof(*flag));
        flag = nullptr;
    }
};

template <class Test, class Take, class BackOff, class Place = InObject>
class BasicTasLock : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        (void)num_threads;
        BackOff::prepare();
        place_.allocate();
    }

    void lock(size_t thread_id) override {
        std::atomic<bool> &flag = place_.get();
        BackOff wait(thread_id);
        while (true) {
            if constexpr (Test::kReadFirst) {
                while (flag.load(std::memory_order_relaxed)) wait.busy();
            }
            if (Take::take(flag)) return;
            wait.lost();
        }
    }

    bool trylock(size_t thread_id) {
        (void)thread_id;
        return Take::take(place_.get());
    }

    void unlock(size_t thread_id) override {
        (void)thread_id;
        place_.get().store(false, std::memory_order_release);
    }

    void destroy() override { place_.release(); }

    std::string name() override { return "tas"; }

private:
    Place place_;
};

// ─── Presets: today's locks ──────────────────────────────────────────────────
// Meant to be the same machine code as the locks they replace.
using HardSpinPreset   = BasicTasLock<TestAndSet, Exchange, NoBackOff>;
using TtasPreset       = BasicTasLock<TestTestAndSet, Exchange, HintWhileBusy>;
using ExpSpinPreset    = BasicTasLock<TestAndSet, Exchange, SevenLoopsThenYield>;
using CxlFastExpPreset = BasicTasLock<TestAndSet, Exchange, HintThenYield<64>, OwnRegion>;
using SpinPreset       = BasicTasLock<TestAndSet, Exchange, YieldEachTime>;

// ─── Candidates ──────────────────────────────────────────────────────────────
template <unsigned kCapNs>
using TasBackOff = BasicTasLock<TestAndSet, Exchange, Exponential<kCapNs, false>>;
template <unsigned kCapNs>
using TtasBackOff = BasicTasLock<TestTestAndSet, Exchange, Exponential<kCapNs, true>>;

}  // namespace variants

#endif  // LOCK_VARIANTS_TAS_FAMILY_HPP
