// ClusterMap reads the L3 caches from a sysfs tree: here a copy of what a
// 24-core, 48-CPU host with four L3 caches says (lib/lock/variants/cluster_map.hpp).

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "../lib/lock/variants/cluster_map.hpp"

#define CHECK(condition)                                              \
    do {                                                              \
        if (!(condition)) {                                           \
            std::printf("line %d: %s failed\n", __LINE__, #condition); \
            return 1;                                                 \
        }                                                             \
    } while (0)

int main() {
    namespace fs = std::filesystem;
    unsetenv("MUTEX_BENCH_CLUSTER_SIZE");
    const fs::path root = fs::temp_directory_path() / ("cluster_map_test_" + std::to_string(getpid()));
    for (int cpu = 0; cpu < 48; cpu++) {
        const int first = cpu % 24 / 6 * 6;
        const fs::path cache = root / ("cpu" + std::to_string(cpu)) / "cache" / "index3";
        fs::create_directories(cache);
        std::ofstream(cache / "shared_cpu_list")
            << first << "-" << first + 5 << "," << first + 24 << "-" << first + 29 << "\n";
    }
    {
        variants::ClusterMap map(root.string());
        CHECK(map.from_hardware());
        CHECK(map.cpus() == 48);
        CHECK(map.clusters(2) == 4);   // every L3, however few threads: they may run anywhere
        CHECK(map.cluster_of_cpu(0) == 0 && map.cluster_of_cpu(5) == 0 && map.cluster_of_cpu(6) == 1);
        CHECK(map.cluster_of_cpu(24) == 0 && map.cluster_of_cpu(47) == 3);
        CHECK(map.cluster_of_cpu(-1) == 0 && map.cluster_of_cpu(1000) == 0);
    }
    {
        variants::ClusterMap map((root / "absent").string());
        CHECK(!map.from_hardware());
        CHECK(map.clusters(1) == 1 && map.clusters(8) == 1 && map.clusters(9) == 2);
        CHECK(map.cluster_of_this_thread(7) == 0 && map.cluster_of_this_thread(8) == 1);
    }
    setenv("MUTEX_BENCH_CLUSTER_SIZE", "2", 1);
    {
        variants::ClusterMap map(root.string());
        CHECK(!map.from_hardware());
        CHECK(map.clusters(5) == 3 && map.cluster_of_this_thread(4) == 2);
    }
    fs::remove_all(root);
    std::printf("ok\n");
    return 0;
}
