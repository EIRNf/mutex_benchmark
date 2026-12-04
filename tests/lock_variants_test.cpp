// Every lock variant (lib/lock/variants/, -Dinc_variants): two instances held
// at once by each thread, each guarding a plain counter, so that a missing
// handoff order, shared instance state or a wrong size shows. Meant to be built
// with the sanitizers too. Skipped (77) in builds without the variants.
//
//   lock_variants_test [-n rounds] [-t threads] [lock ...]     (default: every variant)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "bench_utils.hpp"

static bool check(const std::string &name, std::size_t threads, int rounds) {
    const MutexKind *kind = mutex_kind(name.c_str());
    if (kind == nullptr) {
        std::printf("%s: unknown lock\n", name.c_str());
        return false;
    }
    std::unique_ptr<SoftwareMutex> a(kind->make()), b(kind->make());
    a->init(threads);
    b->init(threads);
    const bool named = a->name() == name;
    long first = 0, both = 0;
    std::vector<std::thread> workers;
    for (std::size_t id = 0; id < threads; id++) {
        workers.emplace_back([&, id] {
            for (int i = 0; i < rounds; i++) {
                a->lock(id);
                first++;
                b->lock(id);
                both++;
                b->unlock(id);
                a->unlock(id);
                b->lock(id);   // b alone, while others hold a
                both++;
                b->unlock(id);
            }
        });
    }
    for (std::thread &worker : workers) worker.join();
    a->destroy();
    b->destroy();
    const long expected = static_cast<long>(threads) * rounds;
    const bool ok = named && first == expected && both == 2 * expected;
    std::printf("%-26s t=%-2zu %s\n", name.c_str(), threads,
                ok ? "ok" : named ? "LOST UPDATES" : "WRONG NAME");
    std::fflush(stdout);
    return ok;
}

int main(int argc, char **argv) {
    int rounds = 2000;
    std::vector<std::size_t> thread_counts = {1, 2, 5};
    std::vector<std::string> names;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "-n") == 0 && i + 1 < argc) rounds = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "-t") == 0 && i + 1 < argc) thread_counts = {(std::size_t)std::atoi(argv[++i])};
        else names.emplace_back(argv[i]);
    }
    if (names.empty()) {
        for (const std::string &name : mutex_names()) {
            if (name.find('+') != std::string::npos || name.rfind("ref_", 0) == 0) names.push_back(name);
        }
    }
    if (names.empty()) {
        std::printf("this build has no lock variants (-Dinc_variants)\n");
        return 77;
    }
    bool ok = true;
    for (const std::string &name : names) {
        for (std::size_t threads : thread_counts) ok &= check(name, threads, rounds);
    }
    return ok ? 0 : 1;
}
