#ifndef LOCK_LOCK_HPP
#define LOCK_LOCK_HPP

#pragma once

#include <atomic>
#include <thread>

#include <vector>
#include <sched.h>
#include <sanitizer/tsan_interface.h>
#include <semaphore>

// ─── Fences ──────────────────────────────────────────────────────────────────
// A lock built from plain loads and stores (no atomic read-modify-write)
// needs ordering in a few places; each has its own name so every use says
// why it is there (LOCK_PERFORMANCE_PLAN.md, Phase 3 convention):
//
//   Fence()         a write that must be visible before a following read of
//                   another thread's variable (Dekker-style), or any point
//                   that needs everything ordered. A full barrier on every
//                   ISA: x86 lets a store wait in the store buffer while a
//                   later load goes ahead. x86: a locked add of 0 to the
//                   thread's own stack (no shared memory is touched);
//                   arm64: dmb ish.
//   AcquireFence()  end of lock(): the critical section's loads and stores
//                   must not happen before the read that granted entry.
//                   arm64: dmb ishld.
//   ReleaseFence()  in unlock(), before the store that releases the lock: the
//                   critical section's loads and stores must be done first.
//                   arm64: dmb ish.
//   StoreFence()    a store that must be visible before a later store.
//                   arm64: dmb ishst.
//
// x86 (TSO) keeps load→load, load→store and store→store order by itself, so
// the last three need no instruction there, only a compiler barrier. Every
// fence has a "memory" clobber, so the compiler cannot move ordinary
// (non-volatile) memory accesses across it either; the old Fence() lacked
// one, which left a critical section's non-volatile data unordered at the
// compiler level (fixed 2026-11-23).
#define LockCompilerBarrier() __asm__ __volatile__("" ::: "memory")
#if defined(__x86_64)
    #define LockFullFenceAsm()    __asm__ __volatile__("lock; addq $0,128(%%rsp);" ::: "cc", "memory")
    #define LockAcquireFenceAsm() LockCompilerBarrier()
    #define LockReleaseFenceAsm() LockCompilerBarrier()
    #define LockStoreFenceAsm()   LockCompilerBarrier()
#elif defined(__i386)
    #define LockFullFenceAsm()    __asm__ __volatile__("lock; addl $0,128(%%esp);" ::: "cc", "memory")
    #define LockAcquireFenceAsm() LockCompilerBarrier()
    #define LockReleaseFenceAsm() LockCompilerBarrier()
    #define LockStoreFenceAsm()   LockCompilerBarrier()
#elif defined(__ARM_ARCH)
    #define LockFullFenceAsm()    __asm__ __volatile__("dmb ish" ::: "memory")
    #define LockAcquireFenceAsm() __asm__ __volatile__("dmb ishld" ::: "memory")
    #define LockReleaseFenceAsm() __asm__ __volatile__("dmb ish" ::: "memory")
    #define LockStoreFenceAsm()   __asm__ __volatile__("dmb ishst" ::: "memory")
#else
    #error unsupported architecture
#endif

#if defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define LOCK_TSAN_FENCES 1
#  endif
#endif
#if defined(LOCK_TSAN_FENCES)
    // ThreadSanitizer cannot see asm fences; these annotations without an
    // address do not really teach it the ordering either (as before).
    #define Fence() do { __tsan_acquire(nullptr); __tsan_release(nullptr); LockFullFenceAsm(); } while (0)
    #define AcquireFence() Fence()
    #define ReleaseFence() Fence()
    #define StoreFence() Fence()
#else
    #define Fence() LockFullFenceAsm()
    #define AcquireFence() LockAcquireFenceAsm()
    #define ReleaseFence() LockReleaseFenceAsm()
    #define StoreFence() LockStoreFenceAsm()
#endif


#include <semaphore>
#include "../utils/bench_utils.hpp"

// ─── Spin-then-yield for lock-layer grant waits ──────────────────────────────
// Pure spinning collapses once runnable threads outnumber the (performance)
// cores: a spinner burns the cycles its predecessor in the handoff chain
// needs to reach its own unlock (measured: the elevator family and MCS drop
// to ~3-25K ops/s at 12-16T on an ~8-core machine while yielding locks hold
// 150-300K — see ELEVATOR_SET_COMPARISON.md §7.8). Yielding every ~1K spins
// is unreachable on the uncontended fast path and does not change who
// acquires next, only when a waiting core is ceded. Use for lock-layer
// waits; leave short bounded doorway waits as pure spins.
#if defined(__aarch64__) || defined(_M_ARM64)
  #define LockSpinHint() __asm__ volatile("yield")
#elif defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
  #define LockSpinHint() __asm__ volatile("pause")
#else
  #define LockSpinHint() ((void)0)
#endif
#define LockSpinWait(spins) \
    do { if (((++(spins)) & 1023) == 0) sched_yield(); else LockSpinHint(); } while (0)


class SoftwareMutex {
public:
    // Large padding to increase mutex size (e.g., for NUMA testing)
    // Adjust this value to control the size of each mutex object
    // static constexpr size_t MUTEX_PADDING_SIZE = 1000000000; // 1GB per mutex
    // const char name_[MUTEX_PADDING_SIZE] = {'\0'};
    SoftwareMutex() = default;
    virtual ~SoftwareMutex() = default;

    // Initialize the mutex for a given number of threads
    virtual void init(size_t num_threads) = 0;

    // Lock the mutex for the calling thread (thread_id)
    virtual void lock(size_t thread_id) = 0;

    // Unlock the mutex for the calling thread (thread_id)
    virtual void unlock(size_t thread_id) = 0;

    // Cleanup any resources used by the mutex
    virtual void destroy() = 0;

    // Breach check: write our id, then read it back 100 times; another thread
    // in the critical section at the same time overwrites it. `fence` adds a
    // full fence after the write. Leave it off when testing a lock's own
    // ordering: the fence also orders the lock's final read before the
    // critical section's accesses, so it hides a missing acquire fence.
    int criticalSection(size_t thread_id, bool fence = true) {
        *currentId=thread_id;
        if (fence) Fence();
        for (int i=0; i<100; i++){
            if (*currentId!= thread_id){
                throw std::runtime_error(name() + " was breached");
            }
        }
        return 1;
    }

    void sleep() {
        sleeper.acquire();
    }

    void wake(){
        if(!sleeper.try_acquire()){
        }
            sleeper.release();
    }

    std::binary_semaphore sleeper{0};
    virtual std::string name() =0;

    inline void spin_delay_sched_yield() {
        sched_yield();
    }

    // Exponential back-off, as nsync does: spin 1, 2, 4, ... 64 iterations
    // for the first 7 failed attempts, then yield on every later one. The
    // caller owns `attempts` (one counter per wait, on the waiting thread's
    // stack), so the back-off starts over at each lock() and no lock or
    // thread shares it. Until 2026-11-29 the counter was a function-local
    // static shared by every lock and thread and never reset: after 7
    // failures anywhere in the process, every failure only yielded.
    inline void spin_delay_exponential(size_t &attempts) {
        if (attempts < 7) {
            volatile int i;
            for (i = 0; i != 1 << attempts; i+=1);
        } else {
            std::this_thread::yield();
        }
        attempts++;
    }

private:
    volatile unsigned int* currentId= (volatile unsigned int* )malloc(sizeof(unsigned int *));

};

#endif // LOCK_LOCK_HPP