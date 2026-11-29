#include "lock.hpp"
#include <stdexcept>
#include <atomic>
#include <stdio.h>

// TODO: explicit memory ordering.
// Shared state: the tail (lock_) is static and the node pointer a static
// thread_local, so every instance is the same lock (one per process) and a
// thread must not hold two. The inventory facts record it; the Tigon harness
// leaves such locks out (scripts/shim.py).

struct MQNode {
    std::atomic<MQNode*> next;
    std::atomic_bool locked;
};

class MCSMallocMutex : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        (void)num_threads; // Unused

        lock_ = (volatile std::atomic<MQNode*>*)malloc(sizeof(volatile std::atomic<MQNode*>));
        *lock_ = nullptr;
    }

    void lock(size_t thread_id) override {
        (void)thread_id; // Unused

        if (my_node == nullptr) {
            my_node = (MQNode*)malloc(sizeof(MQNode));
        }
        my_node->next = nullptr;
        // my_node.locked may remain uninitialized. 
        // This is fine because if we have the lock we will never
        // access my_node.locked.
        MQNode* predecessor = (*lock_).exchange(my_node);
        // Once the lock._next is swapped, won't be modified
        if (predecessor != nullptr) {
            my_node->locked = true;
            predecessor->next = my_node;
            // printf("%ld: Waiting for unlock...\n", thread_id);
            unsigned spins = 0;
            while (my_node->locked) {
                LockSpinWait(spins);
            }
        }
        // printf("%ld: Locked\n", thread_id);
    }

    void unlock(size_t thread_id) override {
        (void)thread_id; // Unused

        if (my_node->next == nullptr) {
            // CAS with a LOCAL expected copy. This previously passed
            // &my_node directly, and compare_exchange writes the observed
            // value back through the expected pointer on failure — so a
            // failed CAS silently repointed my_node at the current TAIL
            // (another thread's live node). The unlocker then granted
            // through and free()d that foreign node: mutual exclusion
            // breaches and use-after-free (reproduced 5/5 at 4T pre-fix).
            MQNode* expected = my_node;
            if (std::atomic_compare_exchange_strong(
                    lock_,
                    &expected,
                    nullptr
                )) {
                    try_free_my_node();
                    return;
                }
            // If MCSMutex::lock_ is not pointing to this node, but this node's pointer in null,
            // that can only mean there is another node in the process of setting (between lock_.exchange and predecessor->next.store)
            // This almost never happens.
            unsigned spins = 0;
            while (my_node->next.load() == nullptr) {
                LockSpinWait(spins);
            }
        }
        my_node->next.load()->locked.store(false);
        try_free_my_node();
        // printf("%ld: Unlocked\n", thread_id);
    }

    inline void try_free_my_node() {
        if (my_node != nullptr) {
            free((void*)my_node);
            my_node = nullptr;
        }
    }

    void destroy() override {
        free((void*)lock_);
    }

    std::string name() override {
        return "mcs_malloc";
    }
private:
    // Do these need to be volatile?
    static thread_local MQNode *my_node;
    static volatile std::atomic<MQNode*> *lock_;
};

thread_local MQNode *MCSMallocMutex::my_node = nullptr;
volatile std::atomic<MQNode*> *MCSMallocMutex::lock_ = nullptr;