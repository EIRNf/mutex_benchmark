//Cohort TAS Lock: A Hierarchical Test-and-Set NUMA aware spin lock
//Each thread maps to a node. Threads first spin to acqurie a local lock
//Once local lock is acquired, they content to a global lock


#include "lock.hpp"
#include <atomic>
#include <sched.h>
#include <cstdlib>
#include <string>

// TODO(topology): the cohort is thread_id % NUMA_NODES (default 2), not the thread's real
// NUMA node.
// The benchmark can now pin threads and knows each thread's CPU
// (scripts/topology.py, --cpus); map threads from that instead.
// Deferred until there is a multi-socket machine to test on; until
// then this lock is measured as a flat lock. See LOCK_PERFORMANCE_PLAN.md.
#ifndef NUMA_NODES
#define NUMA_NODES 2 //Default to 2 NUMA nodes if not defined.
#endif


struct cohort_tas {

    // global test-and-set lock
    std::atomic_flag glock = ATOMIC_FLAG_INIT;

    //array of local locks, one per NUMA node
    struct local_t {
        std::atomic_flag llock = ATOMIC_FLAG_INIT;
    } lnodes[NUMA_NODES];
};

static cohort_tas* init_ctas() {
    cohort_tas* c = (cohort_tas*)std::malloc(sizeof(cohort_tas));

    //makes sure the global lock is cleared
    c->glock.clear(std::memory_order_relaxed);

    //makes sure the local lock is cleared
    for (int i = 0; i < NUMA_NODES; i++) {
        c->lnodes[i].llock.clear(std::memory_order_relaxed);
    }

    return c;
}

static void destroy_ctas(cohort_tas* c) {
    std::free(c);
}

static void ctas_acquire(cohort_tas* c, size_t thread_id) {
    //find which NUMA node the thread belongs to 
    int node = int(thread_id % NUMA_NODES);
    
    // acquire the local cohort lock
    unsigned spins = 0;
    while (c->lnodes[node].llock.test_and_set(std::memory_order_acquire)) {
        LockSpinWait(spins);
    }

    // acquire global lock
    unsigned gspins = 0;
    while (c->glock.test_and_set(std::memory_order_acquire)) {
        LockSpinWait(gspins);
    }
}

static void ctas_release(cohort_tas* c, size_t thread_id) {
    //find which NUMA node the thread belongs to
    int node = int(thread_id % NUMA_NODES);
    c->glock.clear(std::memory_order_release);
    c->lnodes[node].llock.clear(std::memory_order_release);
}

// FIXME(cohort): incomplete cohort lock; in effect two test-and-set locks
// taken in sequence. ctas_release() drops the global lock on every unlock,
// so the lock is never passed within a cohort, which is the point of
// cohorting (Dice, Marathe, Shavit 2012). A test-and-set local lock also
// cannot tell whether a cohort sibling is waiting.
// TODO(cohort): give each local lock a "successor waiting" flag that waiters
// set; on unlock, if it is set and fewer than a threshold of local handoffs
// have happened, keep the global lock and release only the local one
// (record that the cohort holds the global lock); otherwise release both.
// TODO(label): until then the name promises a cohort lock it is not.
// Tracked in LOCK_PERFORMANCE_PLAN.md ("Tracked source notes") and inventory/LOCK_INVENTORY.md.
class CohortTASLock : public SoftwareMutex {
    cohort_tas* lock_;
    
public:
    CohortTASLock() : lock_(nullptr) {}
    ~CohortTASLock() override {}

    void init(size_t num_threads) override {
        (void)num_threads;
        lock_ = init_ctas();
    }

    void lock(size_t thread_id) override {
        ctas_acquire(lock_, thread_id);
    }

    void unlock(size_t thread_id) override {
        ctas_release(lock_, thread_id);
    }

    void destroy() override {
        destroy_ctas(lock_);
        lock_ = nullptr;
    }

    std::string name() override {
        return "CohortTASLock";
    }
};
