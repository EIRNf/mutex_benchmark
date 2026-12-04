#ifndef LOCK_CLUSTER_MAP_HPP
#define LOCK_CLUSTER_MAP_HPP

#pragma once

// Which cluster of cores a thread belongs to, for the hierarchical locks.
//
// Two kinds of cluster:
//   Numa: a NUMA node that has CPUs. The registered hierarchical locks (hmcs,
//         hclh, cohortPTicket, hbo) use these (user, 2026-12-04: test the
//         cohort locks as they were designed, on the machine's NUMA nodes).
//         A node without CPUs, such as CXL memory, is not a cluster.
//   L3:   an L3 cache. The +l3 variants use these (LOCK_ALIGNMENT_PLAN.md, R5;
//         user, 2026-12-03: try L3 domains on a host with several L3 caches).
//
// A thread asks once, at its first lock(), and the lock keeps the answer for
// that thread id: HCLH needs a thread to stay in one cluster, and a cohort
// lock must release the queue it entered. The benchmarks pin a thread before
// its first lock(), and Tigon pins its own threads, so the answer is where
// the thread runs. An unpinned thread that migrates keeps its old cluster,
// which costs speed, not correctness.
//
// The map comes from, in this order:
//   1. MUTEX_BENCH_CLUSTER_SIZE=K: thread id / K, for either kind (tests, and
//      a host with one node, to exercise the hand-offs between clusters);
//   2. Linux sysfs: /sys/devices/system/node/has_cpu and node<N>/cpulist
//      (Numa); /sys/devices/system/cpu/cpu<N>/cache/index3/shared_cpu_list (L3);
//   3. otherwise: Numa, one cluster (a machine that lists no nodes has one);
//      L3, thread id / 8.

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#ifdef __linux__
#include <sched.h>
#endif

namespace lock_clusters {

enum class Kind { Numa, L3 };

constexpr unsigned kNoCluster = ~0u;

class ClusterMap {
public:
    static constexpr unsigned kDefaultThreadsPerCluster = 8;   // L3 only

    // sysfs: the directory that holds cpu/ and node/.
    explicit ClusterMap(Kind kind, const std::string &sysfs = "/sys/devices/system") {
        const char *forced = std::getenv("MUTEX_BENCH_CLUSTER_SIZE");
        if (forced != nullptr && std::atoi(forced) > 0) {
            threads_per_cluster_ = static_cast<unsigned>(std::atoi(forced));
            return;
        }
        if (kind == Kind::Numa) {
            threads_per_cluster_ = 0;   // without sysfs: one cluster
            read_numa(sysfs + "/node");
        } else {
            read_l3(sysfs + "/cpu");
        }
    }

    // The variants ask for L3 caches; the registered locks for NUMA nodes.
    static const ClusterMap &get(Kind kind = Kind::L3) {
        if (kind == Kind::Numa) {
            static const ClusterMap numa(Kind::Numa);
            return numa;
        }
        static const ClusterMap l3(Kind::L3);
        return l3;
    }

    // Whether clusters come from the machine (else they are groups of thread
    // ids, or one cluster).
    bool from_hardware() const { return !cluster_of_cpu_.empty(); }

    // Clusters a lock for `num_threads` threads must have room for.
    unsigned clusters(std::size_t num_threads) const {
        if (from_hardware()) return clusters_;
        if (threads_per_cluster_ == 0) return 1;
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
        if (threads_per_cluster_ == 0) return 0;
        return static_cast<unsigned>(thread_id / threads_per_cluster_);
    }

    // The NUMA node a cluster stands for (Numa maps from hardware only).
    int node_of_cluster(unsigned cluster) const {
        return cluster < nodes_.size() ? nodes_[cluster] : -1;
    }

    std::size_t cpus() const { return cluster_of_cpu_.size(); }

private:
    static bool read_file(const std::string &path, std::string &text) {
        std::FILE *file = std::fopen(path.c_str(), "r");
        if (file == nullptr) return false;
        char buffer[4096];
        std::size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, file);
        std::fclose(file);
        text.assign(buffer, n);
        return true;
    }

    // A sysfs list such as "0-42,86-128\n"; false if it is malformed.
    static bool parse_list(const std::string &text, std::vector<int> &out) {
        std::size_t i = 0;
        auto number = [&](int &value) {
            if (i >= text.size() || text[i] < '0' || text[i] > '9') return false;
            value = 0;
            while (i < text.size() && text[i] >= '0' && text[i] <= '9') value = value * 10 + (text[i++] - '0');
            return true;
        };
        while (i < text.size() && text[i] != '\n') {
            int low, high;
            if (!number(low)) return false;
            high = low;
            if (i < text.size() && text[i] == '-') {
                i++;
                if (!number(high) || high < low) return false;
            }
            for (int value = low; value <= high; value++) out.push_back(value);
            if (i < text.size() && text[i] == ',') i++;
        }
        return true;
    }

    // Clusters are the nodes that have CPUs, numbered in node order.
    void read_numa(const std::string &node_dir) {
        std::string text;
        std::vector<int> nodes;
        if (!read_file(node_dir + "/has_cpu", text) || !parse_list(text, nodes) || nodes.empty()) return;
        std::vector<unsigned> table;
        for (std::size_t cluster = 0; cluster < nodes.size(); cluster++) {
            std::vector<int> cpus;
            const std::string path = node_dir + "/node" + std::to_string(nodes[cluster]) + "/cpulist";
            if (!read_file(path, text) || !parse_list(text, cpus)) return;
            for (int cpu : cpus) {
                if (static_cast<std::size_t>(cpu) >= table.size()) table.resize(static_cast<std::size_t>(cpu) + 1, 0);
                table[static_cast<std::size_t>(cpu)] = static_cast<unsigned>(cluster);
            }
        }
        if (table.empty()) return;
        nodes_ = nodes;
        cluster_of_cpu_ = table;
        clusters_ = static_cast<unsigned>(nodes.size());
    }

    // "0-5,24-29": the first CPU of the list names the cache.
    void read_l3(const std::string &cpu_dir) {
        std::vector<int> first_cpu;   // per CPU, the lowest CPU sharing its L3
        for (int cpu = 0;; cpu++) {
            std::string base = cpu_dir + "/cpu" + std::to_string(cpu);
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
    std::vector<int> nodes_;   // Numa: the node of each cluster
};

// A thread's cluster, asked for once, at its first lock(), and kept. Each
// entry is written and read only by its own thread. A lock takes `map` from
// ClusterMap::get() in init() and keeps the pointer, so its lock() reaches no
// static state (the inventory and the shim's instance check look for that):
// the map is built once and only read after.
inline unsigned cluster_of(unsigned &entry, std::size_t thread_id, unsigned clusters,
                           const ClusterMap &map) {
    if (entry == kNoCluster) entry = map.cluster_of_this_thread(thread_id) % clusters;
    return entry;
}

}  // namespace lock_clusters

#endif  // LOCK_CLUSTER_MAP_HPP
