// hbo lock: A hierarchial test and set back off lock designed for NUMA systems
// This lock optimizes NUMA architecture and reduces cache invalidations and bus traffic
// Threads in the same NUMA node get more priority for acquiring the lock then threas in other NUMA nodes
// Priority is given through different backoff intervals
//
// Since 2026-12-04 (user: test the cohort locks as they were designed):
//   - a node is a NUMA node that has CPUs (cluster_map.hpp), the one a thread
//     runs on at its first lock(); pin threads. MUTEX_BENCH_CLUSTER_SIZE=K
//     makes groups of K thread ids instead (tests).
//   - the per-node spinning flags are in an ALLOCATE region, one line each, so
//     placement = "locks" reaches them (the lock word is in the lock object,
//     which get_mutex() places already).
// Until then the node was thread id mod 4 and the flags were packed on one
// heap line. Results named hbo from before are that code's. The acquire path
// is unchanged.

#include "lock.hpp"
#include "cluster_map.hpp"
#include "../utils/cxl_utils.hpp"
#include "../utils/region_layout.hpp"
#include <atomic>
#include <thread>
#include <string>
#include <limits>
#include <new>

class hbo_lock : public SoftwareMutex {
private:

    // A special value that indicates that the lock is free
    static const unsigned long FREE = std::numeric_limits<unsigned long>::max(); 

    // Constants for backoff for local and remote spinning
    static const int BACKOFF_BASE = 10;
    static const int BACKOFF_CAP = 1000;
    static const int REMOTE_BACKOFF_BASE = 50;
    static const int REMOTE_BACKOFF_CAP = 5000;
    static const int GET_ANGRY_LIMIT = 10;

    std::atomic<unsigned long> lock_; // Globlal lock holder, represented by ID
    volatile char* raw_ = nullptr;    // the region: spinning flags, then each thread's node
    size_t region_size_ = 0;
    std::atomic<unsigned long>* spinning_ = nullptr;  // per node, one line each
    size_t spinning_stride_ = 0;
    unsigned* node_of_ = nullptr;     // per thread, set at its first lock()
    const lock_clusters::ClusterMap* map_ = nullptr;   // from init(); see cluster_map.hpp
    unsigned num_nodes_ = 1;

    // Shared state per node for spinning threads
    std::atomic<unsigned long>& is_spinning(size_t node) {
        return *reinterpret_cast<std::atomic<unsigned long>*>(
            reinterpret_cast<char*>(spinning_) + node * spinning_stride_);
    }

    // Identify which NUMA node a thread belongs to
    size_t get_node_id(size_t thread_id) {
        return lock_clusters::cluster_of(node_of_[thread_id], thread_id, num_nodes_, *map_);
    }

    // The method for calculating backoff time 
    // This is to reduce contention and give local threads priority
    void backoff(int* b, int cap) {
        for (int i = 0; i < *b; ++i) {
            std::this_thread::yield();
        }
        *b = std::min(*b * 2, cap);
    }

    // The thread firsts tries to acquire the lock using a simple CAS
    //If that fails, it enters a slow path where it spins, either locally or remotely
    // This ensures that the lock is NUMA aware and reduces contention
    void hbo_acquire_slowpath(size_t thread_id, unsigned long tmp) {
        int b;
        int get_angry = 0;
        size_t my_node = get_node_id(thread_id);

    start:
        if (tmp == my_node) {
            // If the lock is held by the same node, we can be more aggressive towards acquiring it
            b = BACKOFF_BASE;
            while (true) {
                backoff(&b, BACKOFF_CAP);
                unsigned long expected = FREE;
                if (lock_.compare_exchange_strong(expected, my_node, std::memory_order_acquire)) {
                    return;
                }
                tmp = lock_.load(std::memory_order_relaxed);

                // If the lock is transfered to another node
                // during this time, we need to restart the process
                if (tmp != my_node) {
                    backoff(&b, BACKOFF_CAP);
                    goto restart;
                }
            }
        } else {
            // If the lock is held by a different node, the thread applies a less aggressive backoff strategy
            b = REMOTE_BACKOFF_BASE;

            // Global throttling (Radovic and Hagersten's HBO_GT): one thread of a
            // node spins on a remotely held lock at a time; its node mates wait
            // here until it leaves. is_spinning() is per lock, so it only says
            // whether someone spins: FREE = nobody. Whoever sets it keeps trying
            // for the lock and clears it on both ways out, so it cannot stay set.
            // Until 2026-12-02 this compared the lock's value with the flag, so
            // with the lock free and nobody spinning (both FREE) a waiter waited
            // for someone else to take the lock, forever if nobody did.
            while (is_spinning(my_node).load(std::memory_order_relaxed) != FREE) {
                std::this_thread::yield();
            }
            is_spinning(my_node).store(my_node, std::memory_order_relaxed);

            while (true) {
                backoff(&b, REMOTE_BACKOFF_CAP);
                unsigned long expected = FREE;
                if (lock_.compare_exchange_strong(expected, my_node, std::memory_order_acquire)) {
                    is_spinning(my_node).store(FREE, std::memory_order_relaxed);
                    return;
                }
                tmp = lock_.load(std::memory_order_relaxed);

                // If during this time, the lock is transferred to the same node
                // we need to restart the process
                if (tmp == my_node) {
                    is_spinning(my_node).store(FREE, std::memory_order_relaxed);
                    goto restart;
                }

                // After a certain amount of time, the thread gets "angry"
                // and starts to contend more aggressively
                // this feature ensures fairness and prevents starvation
                if (++get_angry >= GET_ANGRY_LIMIT) {
                    b = BACKOFF_BASE; 
                }
            }
        }

    restart:

        //tries to acquire the lock again
        //If it fails, it goes back to the start
        tmp = lock_.load(std::memory_order_relaxed);
        if (tmp == FREE) {
            unsigned long expected = FREE;
            if (lock_.compare_exchange_strong(expected, my_node, std::memory_order_acquire)) {
                return;
            }
        }
        goto start;
    }

public:
    hbo_lock() : lock_(FREE) {}

    void init(size_t num_threads) override {
        map_ = &lock_clusters::ClusterMap::get(lock_clusters::Kind::Numa);
        num_nodes_ = map_->clusters(num_threads);

        RegionLayout layout;
        auto spinning = layout.reserve_strided_array<std::atomic<unsigned long>>(num_nodes_);
        auto node_of = layout.reserve_array<unsigned>(num_threads);
        region_size_ = layout.total_size() + RegionLayout::kAlignSlack;
        raw_ = (volatile char*)ALLOCATE(region_size_);
        volatile char* region = RegionLayout::line_aligned(raw_);

        spinning_ = RegionLayout::resolve_strided(spinning, region, 0);
        spinning_stride_ = spinning.stride;
        for (size_t i = 0; i < num_nodes_; ++i) {
            new (&is_spinning(i)) std::atomic<unsigned long>{FREE};
        }
        node_of_ = RegionLayout::resolve(node_of, region);
        for (size_t i = 0; i < num_threads; ++i) {
            node_of_[i] = lock_clusters::kNoCluster;
        }
    }

    void lock(size_t thread_id) override {
        size_t my_node = get_node_id(thread_id);
        unsigned long expected = FREE;

        // Try to acquire the lock diretly using a CAS operation
        // If it fails, enter the slow path 
        if (lock_.compare_exchange_strong(expected, my_node, std::memory_order_acquire)) {
            return;
        }

        unsigned long observed = lock_.load(std::memory_order_relaxed);
        hbo_acquire_slowpath(thread_id, observed);
    }

    void unlock(size_t thread_id) override {
        (void)thread_id;
        lock_.store(FREE, std::memory_order_release);
    }

    void destroy() override {
        FREE((void*)raw_, region_size_);
        raw_ = nullptr;
    }

    std::string name() override {
        return "hbo";
    }
};

