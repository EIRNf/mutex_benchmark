#ifndef UTILS_BREACH_CHECK_HPP
#define UTILS_BREACH_CHECK_HPP

#include <cstddef>
#include <new>
#include <stdexcept>
#include <string>

#include "../lock/lock.hpp"

// The benchmarks' breach check: the thread in the critical section writes its
// id, then reads it back 100 times; another thread in the critical section at
// the same time overwrites it. It belongs to the benchmark, on its own cache
// line. Until 2026-11-29 it was a word every SoftwareMutex malloc'd for itself
// (and never freed), so every lock instance paid for it, Tigon's millions of
// latches included.
//
// `fence` adds a full fence after the write. Leave it off when testing a lock's
// own ordering: the fence also orders the lock's final read before the critical
// section's accesses, so it hides a missing acquire fence.
struct alignas(std::hardware_destructive_interference_size) BreachCheck {
    volatile unsigned int current_id = 0;

    int enter(size_t thread_id, bool fence, SoftwareMutex *lock) {
        current_id = static_cast<unsigned int>(thread_id);
        if (fence) Fence();
        for (int i = 0; i < 100; i++) {
            if (current_id != thread_id) {
                throw std::runtime_error(lock->name() + " was breached");
            }
        }
        return 1;
    }
};

#endif // UTILS_BREACH_CHECK_HPP
