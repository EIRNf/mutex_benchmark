// TODO(rework) (2026-12-02): kept in the library, but needs modification before its results
// mean what its name says: it allocates and frees a node on every acquisition (an mmap each in a
// -Dhardware_cxl build) instead of recycling nodes, and its tail is static.
// See LOCK_PERFORMANCE_PLAN.md (decisions log, 2026-12-02).

#include "../utils/cxl_utils.hpp"

#include "lock.hpp"
#include <stdexcept>
#include <atomic>
#include <stdio.h>
#include <time.h>
#include <assert.h>

// TODO: allocate once and keep using that.
// Shared state: the tail is static and the node a static thread_local, so
// every instance is the same lock (one per process) and a thread must not
// hold two. The inventory facts record it; the Tigon harness leaves such
// locks out (scripts/shim.py).

class CLHMutex : public virtual SoftwareMutex {
public:
    struct Node {
        std::atomic_bool successor_must_wait;
    };

    void init(size_t num_threads) override {
        (void)num_threads; // Unused

        // The lock starts off unlocked by setting tail to a pointer
        // to some true value so that the next successor can immediately lock.
        // This means that predecessor is never a null pointer.
        //
        // Sized as sizeof(struct Node), matching every other place a Node is
        // allocated/freed in this file (lock()'s ALLOCATE, the predecessor
        // FREE, and destroy()'s FREE) -- this sentinel node was previously
        // sized as sizeof(struct Node*) (a pointer, not the object it points
        // to), an alloc/free size mismatch under -Dcxl/-Dhardware_cxl.
        tail = (struct Node*)ALLOCATE(sizeof(struct Node));
        tail.load()->successor_must_wait = false;
    }

    void lock(size_t thread_id) override {
        (void)thread_id; // Unused

        node = (struct Node*)ALLOCATE(sizeof(struct Node));
        node->successor_must_wait = true;
        struct Node *predecessor = tail.exchange(node, std::memory_order_relaxed);
        unsigned spins = 0;
        while (predecessor->successor_must_wait) { LockSpinWait(spins); }
        FREE((void*)predecessor, sizeof(struct Node));
    }

    void unlock(size_t thread_id) override {
        (void)thread_id; // Unused

        node->successor_must_wait = false;
    }

    void destroy() override {
        FREE((void*)tail, sizeof(struct Node));
    }

    std::string name() override {
        return "clh";
    }
private:
    static std::atomic<struct Node*> tail;
    static thread_local struct Node *node;
};
std::atomic<struct CLHMutex::Node*> CLHMutex::tail;
thread_local struct CLHMutex::Node *CLHMutex::node;