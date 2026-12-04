// What the lock variants assume about this machine (LOCK_ALIGNMENT_PLAN.md,
// R0): how long one spin hint and one NOP take, which the references use to
// count back-off, and which CPUs share an L3 cache, which are the clusters of
// the hierarchical variants.
//
//   taskset -c 2 build/apps/host_facts/host_facts

#include <cstdio>

#include "../../lib/lock/variants/cluster_map.hpp"
#include "../../lib/lock/variants/common.hpp"

template <class Body>
static double best_ns(int count, Body body) {
    double best = 1e30;
    for (int trial = 0; trial < 20; trial++) {
        auto begin = std::chrono::steady_clock::now();
        for (int i = 0; i < count; i++) body();
        auto end = std::chrono::steady_clock::now();
        best = std::min(best, std::chrono::duration<double, std::nano>(end - begin).count() / count);
    }
    return best;
}

int main() {
    std::printf("cache line (padding)   %zu B\n", variants::kLine);
    std::printf("spin hint              %.2f ns\n", best_ns(20000, [] { LockSpinHint(); }));
    std::printf("nop (with loop)        %.2f ns\n", best_ns(20000, [] { __asm__ __volatile__("nop"); }));
    for (int ns : {50, 250, 1000, 4000, 16000}) {
        std::printf("hints for %5d ns      %u\n", ns, variants::hints_for_ns(ns));
    }
    const auto &map = variants::ClusterMap::get();
    if (!map.from_hardware()) {
        std::printf("clusters               no L3 map here: groups of thread ids\n");
        return 0;
    }
    std::printf("clusters (L3 caches)   %u\n", map.clusters(0));
    for (unsigned cluster = 0; cluster < map.clusters(0); cluster++) {
        std::printf("  L3 %u: CPUs", cluster);
        for (std::size_t cpu = 0; cpu < map.cpus(); cpu++) {
            if (map.cluster_of_cpu(static_cast<int>(cpu)) == cluster) std::printf(" %zu", cpu);
        }
        std::printf("\n");
    }
    return 0;
}
