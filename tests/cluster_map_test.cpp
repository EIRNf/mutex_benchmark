// ClusterMap (lib/lock/cluster_map.hpp) from fake sysfs trees:
//   - L3: a 24-core, 48-CPU host with four L3 caches;
//   - NUMA: the Xeon 6787P host, one socket split in two nodes (sub-NUMA
//     clustering) plus a CXL node without CPUs.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "../lib/lock/cluster_map.hpp"

#define CHECK(condition)                                              \
    do {                                                              \
        if (!(condition)) {                                           \
            std::printf("line %d: %s failed\n", __LINE__, #condition); \
            return 1;                                                 \
        }                                                             \
    } while (0)

using lock_clusters::ClusterMap;
using lock_clusters::Kind;

int main() {
    namespace fs = std::filesystem;
    unsetenv("MUTEX_BENCH_CLUSTER_SIZE");
    const fs::path root = fs::temp_directory_path() / ("cluster_map_test_" + std::to_string(getpid()));
    for (int cpu = 0; cpu < 48; cpu++) {
        const int first = cpu % 24 / 6 * 6;
        const fs::path cache = root / "cpu" / ("cpu" + std::to_string(cpu)) / "cache" / "index3";
        fs::create_directories(cache);
        std::ofstream(cache / "shared_cpu_list")
            << first << "-" << first + 5 << "," << first + 24 << "-" << first + 29 << "\n";
    }
    // Nodes 0 and 1 have CPUs, node 2 (CXL) has none and is not in has_cpu.
    fs::create_directories(root / "node" / "node0");
    fs::create_directories(root / "node" / "node1");
    fs::create_directories(root / "node" / "node2");
    std::ofstream(root / "node" / "has_cpu") << "0-1\n";
    std::ofstream(root / "node" / "node0" / "cpulist") << "0-42,86-128\n";
    std::ofstream(root / "node" / "node1" / "cpulist") << "43-85,129-171\n";
    std::ofstream(root / "node" / "node2" / "cpulist") << "\n";
    {
        ClusterMap map(Kind::L3, root.string());
        CHECK(map.from_hardware());
        CHECK(map.cpus() == 48);
        CHECK(map.clusters(2) == 4);   // every L3, however few threads: they may run anywhere
        CHECK(map.cluster_of_cpu(0) == 0 && map.cluster_of_cpu(5) == 0 && map.cluster_of_cpu(6) == 1);
        CHECK(map.cluster_of_cpu(24) == 0 && map.cluster_of_cpu(47) == 3);
        CHECK(map.cluster_of_cpu(-1) == 0 && map.cluster_of_cpu(1000) == 0);
    }
    {
        ClusterMap map(Kind::Numa, root.string());
        CHECK(map.from_hardware());
        CHECK(map.cpus() == 172);
        CHECK(map.clusters(1) == 2 && map.clusters(200) == 2);   // the CXL node is not a cluster
        CHECK(map.cluster_of_cpu(0) == 0 && map.cluster_of_cpu(42) == 0 && map.cluster_of_cpu(43) == 1);
        CHECK(map.cluster_of_cpu(85) == 1 && map.cluster_of_cpu(86) == 0 && map.cluster_of_cpu(128) == 0);
        CHECK(map.cluster_of_cpu(129) == 1 && map.cluster_of_cpu(171) == 1);
        CHECK(map.node_of_cluster(0) == 0 && map.node_of_cluster(1) == 1 && map.node_of_cluster(2) == -1);
    }
    // Clusters are numbered in node order, whatever the node numbers are.
    std::ofstream(root / "node" / "has_cpu") << "1,3\n";
    fs::create_directories(root / "node" / "node3");
    std::ofstream(root / "node" / "node3" / "cpulist") << "0-42,86-128\n";
    {
        ClusterMap map(Kind::Numa, root.string());
        CHECK(map.clusters(4) == 2 && map.node_of_cluster(0) == 1 && map.node_of_cluster(1) == 3);
        CHECK(map.cluster_of_cpu(43) == 0 && map.cluster_of_cpu(0) == 1);
    }
    {
        ClusterMap l3(Kind::L3, (root / "absent").string());
        CHECK(!l3.from_hardware());
        CHECK(l3.clusters(1) == 1 && l3.clusters(8) == 1 && l3.clusters(9) == 2);
        CHECK(l3.cluster_of_this_thread(7) == 0 && l3.cluster_of_this_thread(8) == 1);
        ClusterMap numa(Kind::Numa, (root / "absent").string());   // no NUMA nodes: one cluster
        CHECK(!numa.from_hardware());
        CHECK(numa.clusters(1) == 1 && numa.clusters(64) == 1 && numa.cluster_of_this_thread(63) == 0);
    }
    setenv("MUTEX_BENCH_CLUSTER_SIZE", "2", 1);
    for (Kind kind : {Kind::L3, Kind::Numa}) {
        ClusterMap map(kind, root.string());
        CHECK(!map.from_hardware());
        CHECK(map.clusters(5) == 3 && map.cluster_of_this_thread(4) == 2);
    }
    fs::remove_all(root);
    std::printf("ok\n");
    return 0;
}
