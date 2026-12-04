#include "lock.hpp"
#include "cluster_map.hpp"
#include "../utils/cxl_utils.hpp"
#include "../utils/region_layout.hpp"

#include <atomic>
#include <cstdint>
#include <new>
#include <string>

/*
CohortPTicketLock: NUMA-aware hierarchical partitioned ticket spinlock (lock
cohorting, Dice, Marathe and Shavit): a ticket lock per cohort, and a global
partitioned ticket lock that a cohort holds for a batch of up to THRESHOLD
local hand-offs.

Partitioned ticket lock has a grant array while normal ticket lock has a single grant
Partitioned ticket lock can scale with much higher node counts than ticket lock

Since 2026-12-04 (user: test the cohort locks as they were designed):
  - a cohort is a NUMA node that has CPUs (cluster_map.hpp), the node a thread
    runs on at its first lock(); pin threads. MUTEX_BENCH_CLUSTER_SIZE=K makes
    cohorts of K thread ids instead (tests).
  - all state is in one ALLOCATE region, so placement = "locks" reaches it
    (the screened cohortPTicket+region, LOCK_ALIGNMENT_PLAN.md R5), with one
    grant slot per cohort at least (a power of two, 2 or more), as the paper.
Until then the cohort was thread id mod 2 and the state came from
posix_memalign, outside the CXL placement. Results named cohortPTicket from
before are that code's. The acquire and release steps are unchanged.
*/

// Configuration parameteres
static const int THRESHOLD = 64;

// Local Ticket lock, one line per cohort (the region's stride)
struct tkt {
    std::atomic<unsigned long> request{0}, grant{0}, visitors{0};
    std::atomic<int>           state{1};   // 1=GLOBAL_RELEASE, 2=LOCAL_RELEASE, 3=BUSY
    unsigned long              gstate{0};  // Global ticket number
};

static unsigned long tkt_acquire(tkt* l) {
    auto me = l->request.fetch_add(1, std::memory_order_acquire);
    unsigned spins = 0;
    while (l->grant.load(std::memory_order_acquire) != me) {
        LockSpinWait(spins);
    }
    return me;
}
static void tkt_release(tkt* l) {
    l->grant.fetch_add(1, std::memory_order_release);
}

// global paritioned ticket lock
// grantline reprsetns a per NUAM node grant slot (one line each)
struct grantline { std::atomic<int> grant{0}; };

struct ptkt {
    std::atomic<unsigned long> request{0};
    grantline*                 grants = nullptr;   // read by every acquirer, next to the counter
    size_t                     stride = 0;          // bytes from one grant slot to the next
    unsigned long              mask = 0;            // slots - 1 (slots: a power of two)

    grantline& slot(unsigned long ticket) {
        return *reinterpret_cast<grantline*>(reinterpret_cast<char*>(grants) + (ticket & mask) * stride);
    }
};

static unsigned long ptkt_acquire(ptkt* g) {
    auto me = g->request.fetch_add(1, std::memory_order_acquire);
    grantline& slot = g->slot(me);
    unsigned spins = 0;
    while (slot.grant.load(std::memory_order_acquire) != (int)me) {
        LockSpinWait(spins);
    }
    return me;
}
static void ptkt_release(ptkt* g, unsigned long me) {
    auto next = me + 1;
    g->slot(next).grant.store((int)next, std::memory_order_release);
}

// acquires the cohort partitioned ticket lock
static void c_acquire(ptkt* glock, tkt* local) {
    tkt_acquire(local); //Acquire local ticket lock

    if (local->state.load(std::memory_order_relaxed) == 1 ) {
        local->gstate   = ptkt_acquire(glock);
        local->visitors.store(0, std::memory_order_relaxed);
    } else {
        local->visitors.fetch_add(1, std::memory_order_relaxed);
    }
    local->state.store(3, std::memory_order_relaxed);
}

static void c_release(ptkt* glock, tkt* local) {
    auto req   = local->request.load(std::memory_order_relaxed);
    auto gr    = local->grant.load(std::memory_order_relaxed);
    auto vis   = local->visitors.load(std::memory_order_relaxed);
    bool alone = ((req - 1) == gr);

    if (alone || vis >= THRESHOLD) {
        local->state.store(1, std::memory_order_relaxed);
        ptkt_release(glock, local->gstate);
    } else {
        local->state.store(2, std::memory_order_relaxed);
    }
    tkt_release(local);
}

class CohortPTicketLock : public SoftwareMutex {
public:
    CohortPTicketLock() {}
    ~CohortPTicketLock() override {}

    void init(size_t num_threads) override {
        map_ = &lock_clusters::ClusterMap::get(lock_clusters::Kind::Numa);
        cohorts_ = map_->clusters(num_threads);
        unsigned long slots = 2;
        while (slots < cohorts_) slots *= 2;

        RegionLayout layout;
        auto global = layout.reserve_strided_array<ptkt>(1);
        auto grants = layout.reserve_strided_array<grantline>(slots);
        auto locals = layout.reserve_strided_array<tkt>(cohorts_);
        auto cohort_of = layout.reserve_array<unsigned>(num_threads);   // written once per thread
        region_size_ = layout.total_size() + RegionLayout::kAlignSlack;
        raw_ = (volatile char*)ALLOCATE(region_size_);
        volatile char* region = RegionLayout::line_aligned(raw_);

        glock_ = new (RegionLayout::resolve_strided(global, region, 0)) ptkt;
        for (unsigned long i = 0; i < slots; i++) new (RegionLayout::resolve_strided(grants, region, i)) grantline;
        glock_->grants = RegionLayout::resolve_strided(grants, region, 0);
        glock_->stride = grants.stride;
        glock_->mask = slots - 1;
        for (unsigned i = 0; i < cohorts_; i++) new (RegionLayout::resolve_strided(locals, region, i)) tkt;
        locals_ = RegionLayout::resolve_strided(locals, region, 0);
        local_stride_ = locals.stride;
        cohort_of_ = RegionLayout::resolve(cohort_of, region);
        for (size_t i = 0; i < num_threads; i++) cohort_of_[i] = lock_clusters::kNoCluster;
    }

    void lock(size_t thread_id) override {
        unsigned cohort = lock_clusters::cluster_of(cohort_of_[thread_id], thread_id, cohorts_, *map_);
        c_acquire(glock_, local(cohort));
    }

    void unlock(size_t thread_id) override {
        c_release(glock_, local(cohort_of_[thread_id]));
    }

    void destroy() override {
        FREE((void*)raw_, region_size_);
        raw_ = nullptr;
    }

    std::string name() override { return "cohortPTicket"; }

private:
    tkt* local(unsigned cohort) {
        return reinterpret_cast<tkt*>(reinterpret_cast<char*>(locals_) + cohort * local_stride_);
    }

    volatile char* raw_ = nullptr;
    size_t region_size_ = 0;
    ptkt* glock_ = nullptr;
    tkt* locals_ = nullptr;
    size_t local_stride_ = 0;
    unsigned* cohort_of_ = nullptr;
    const lock_clusters::ClusterMap* map_ = nullptr;   // from init(); see cluster_map.hpp
    unsigned cohorts_ = 1;
};
