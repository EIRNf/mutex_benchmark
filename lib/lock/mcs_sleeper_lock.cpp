#include "lock.hpp"
#include <semaphore>
#include <stdexcept>
#include <atomic>
#include <stdio.h>

// TODO: explicit memory ordering.
// Shared state: the tail (lock_) is static and the queue node a static
// thread_local, so every instance is the same lock (one per process) and a
// thread must not hold two. The inventory facts record it; the Tigon harness
// leaves such locks out (scripts/shim.py).

struct QNodeSleeper {
    std::atomic<QNodeSleeper*> next;
    std::binary_semaphore locked{0};
};

class MCSSleeperMutex : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        (void)num_threads; // Unused
    }

    void lock(size_t thread_id) override {
        (void)thread_id; // Unused

        my_node.next.store(nullptr);
        // my_node.locked may remain uninitialized. 
        // This is fine because if we have the lock we will never
        // access my_node.locked.
        QNodeSleeper* predecessor = lock_.exchange(&my_node);
        // Once the lock._next is swapped, won't be modified
        if (predecessor != nullptr) {
            // my_node.locked.try_acquire();
            predecessor->next.store(&my_node);
            // printf("%ld: Waiting for unlock...\n", thread_id);
            my_node.locked.acquire();
        }
        // printf("%ld: Locked\n", thread_id);
    }

    void unlock(size_t thread_id) override {
        (void)thread_id; // Unused

        if (my_node.next.load() == nullptr) {
            QNodeSleeper* my_node_p = &my_node;
            if (std::atomic_compare_exchange_strong(
                    &lock_,
                    &my_node_p,
                    nullptr
                )) {
                    // printf("%ld: Successfully std::atomic_compare_exchanged, unlocked\n", thread_id);
                    return;
                }
            // If MCSMutex::lock_ is not pointing to this node, but this node's pointer in null,
            // that can only mean there is another node in the process of setting (between lock_.exchange and predecessor->next.store)
            // This almost never happens.
            unsigned spins = 0;
            while (my_node.next.load() == nullptr) {
                LockSpinWait(spins);
            }
        }

        my_node.next.load()->locked.release();
        

        // printf("%ld: Unlocked\n", thread_id);
    }

    void destroy() override {

    }

    std::string name() override {
        return "mcs_sleeper";
    }
private:
    // Do these need to be volatile?
    static thread_local QNodeSleeper my_node;
    static volatile std::atomic<QNodeSleeper*> lock_;
};

thread_local QNodeSleeper MCSSleeperMutex::my_node;
volatile std::atomic<QNodeSleeper*> MCSSleeperMutex::lock_ = nullptr;