#ifndef LOCK_VARIANTS_CLUSTER_MAP_HPP
#define LOCK_VARIANTS_CLUSTER_MAP_HPP

#pragma once

// Which cluster of cores a thread belongs to, for the hierarchical locks.
//
// The cluster is the L3 cache (user, 2026-12-03: try L3 domains on the CXL
// host, which has one socket but several L3 caches). A hand-off inside one L3
// does not leave it, so it is a real hierarchy; our hierarchical locks'
// current clusters are made up from the thread id (TODO(topology)).
//
// A thread asks once, at its first lock(), and the lock keeps the answer for
// that thread id: HCLH needs a thread to stay in one cluster, and a cohort
// lock must release the queue it entered. An unpinned thread that migrates
// keeps its old cluster, which costs speed, not correctness. Pin threads
// (pin = "compact") for numbers that mean something.
//
// The map comes from, in this order:
//   1. MUTEX_BENCH_CLUSTER_SIZE=K: thread id / K (tests, and machines that do
//      not say where their caches are);
//   2. Linux: /sys/devices/system/cpu/cpu*/cache/index3/shared_cpu_list;
//   3. otherwise thread id / 8, as hclh does.

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#ifdef __linux__
#include <sched.h>
#endif

namespace variants {

class ClusterMap {
public:
    static constexpr unsigned kDefaultThreadsPerCluster = 8;

    explicit ClusterMap(const std::string &sysfs = "/sys/devices/system/cpu") {
        const char *forced = std::getenv("MUTEX_BENCH_CLUSTER_SIZE");
        if (forced != nullptr && std::atoi(forced) > 0) {
            threads_per_cluster_ = static_cast<unsigned>(std::atoi(forced));
            return;
        }
        read_sysfs(sysfs);
    }

    static const ClusterMap &get() {
        static const ClusterMap map;
        return map;
    }

    // Whether clusters are L3 caches (else they are groups of thread ids).
    bool from_hardware() const { return !cluster_of_cpu_.empty(); }

    // Clusters a lock for `num_threads` threads must have room for.
    unsigned clusters(std::size_t num_threads) const {
        if (from_hardware()) return clusters_;
        return static_cast<unsigned>((num_threads + threads_per_cluster_ - 1) / threads_per_cluster_);
    }

    unsigned cluster_of_cpu(int cpu) const {
        if (cpu < 0 || static_cast<std::size_t>(cpu) >= cluster_of_cpu_.size()) return 0;
        return cluster_of_cpu_[static_cast<std::size_t>(cpu)];
    }

    // The calling thread's cluster, below clusters(). Call it once per thread.
    unsigned cluster_of_this_thread(std::size_t thread_id) const {
#ifdef __linux__
        if (from_hardware()) return cluster_of_cpu(sched_getcpu());
#endif
        return static_cast<unsigned>(thread_id / threads_per_cluster_);
    }

    std::size_t cpus() const { return cluster_of_cpu_.size(); }

private:
    // "0-5,24-29": the first CPU of the list names the cache.
    void read_sysfs(const std::string &sysfs) {
        std::vector<int> first_cpu;   // per CPU, the lowest CPU sharing its L3
        for (int cpu = 0;; cpu++) {
            std::string base = sysfs + "/cpu" + std::to_string(cpu);
            std::FILE *file = std::fopen((base + "/cache/index3/shared_cpu_list").c_str(), "r");
            if (file == nullptr) break;   // no such CPU, offline, or no L3 listed
            int first = -1;
            int read = std::fscanf(file, "%d", &first);
            std::fclose(file);
            if (read != 1 || first < 0) return;
            first_cpu.push_back(first);
        }
        std::vector<int> seen;
        for (int first : first_cpu) {
            std::size_t i = 0;
            while (i < seen.size() && seen[i] != first) i++;
            if (i == seen.size()) seen.push_back(first);
            cluster_of_cpu_.push_back(static_cast<unsigned>(i));
        }
        clusters_ = static_cast<unsigned>(seen.size());
    }

    unsigned threads_per_cluster_ = kDefaultThreadsPerCluster;
    unsigned clusters_ = 0;
    std::vector<unsigned> cluster_of_cpu_;
};

constexpr unsigned kNoCluster = ~0u;

}  // namespace variants

#endif  // LOCK_VARIANTS_CLUSTER_MAP_HPP
