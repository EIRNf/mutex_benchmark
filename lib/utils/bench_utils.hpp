#ifndef __BENCH_UTILS_HPP_
#define __BENCH_UTILS_HPP_

#pragma once

#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>
#include <memory>
#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <vector>

#include "../lock/lock.hpp"

class SoftwareMutex;

struct per_thread_stats {
    int thread_id;
    int num_iterations;

    double run_time;
    struct timespec start_time;
    struct timespec end_time;
    // Vector reallocation could waste some thread time.
    std::vector<double> lock_times;
};


struct run_stats {
    int num_threads;
    struct per_thread_stats **thread_stats;
    struct rusage usage;
};

// Use getrusage  to record resource usage

void record_rusage(bool csv);
void print_rusage(struct rusage *usage, bool csv);

void init_lock_timer(struct per_thread_stats *stats);
void start_lock_timer(struct per_thread_stats *stats);
void end_lock_timer(struct per_thread_stats *stats);
void destroy_lock_timer(struct per_thread_stats *stats);

// void start_timer(struct per_thread_stats *stats);
// void end_timer(struct per_thread_stats *stats);

// void report_thread_stats(struct per_thread_stats *stats, bool csv = false, bool thread_level = true);
void report_run_latency(struct run_stats *stats);

void report_thread_latency(struct per_thread_stats *stats, bool csv, bool thread_level);

void busy_sleep(size_t iterations);
SoftwareMutex *get_mutex(const char *mutex_name, size_t num_threads);
// What get_mutex() calls to build a `mutex_name` (a new, uninitialized lock),
// or nullptr for an unknown name. For callers that build many instances of
// one lock (the preload shim builds one per mutex it claims): look the name
// up once, then call the factory. Valid until the program's static objects
// are destroyed.
using MutexFactory = std::function<SoftwareMutex *()>;
const MutexFactory *mutex_factory(const char *mutex_name);
// Everything known about one lock: `make` as above; `place` builds a new,
// uninitialized lock at `where` (at least `size` bytes, aligned to `align`)
// and returns it (destroy with ~SoftwareMutex(), not delete). For the preload
// shim's co-located site path. Same lifetime as mutex_factory()'s result.
struct MutexKind {
    MutexFactory make;
    SoftwareMutex *(*place)(void *where);
    size_t size;
    size_t align;
};
const MutexKind *mutex_kind(const char *mutex_name);
// Every name get_mutex() accepts in this build, sorted.
std::vector<std::string> mutex_names();
#ifdef __linux__
void numa_delete(SoftwareMutex* ptr);
#endif

#endif // __BENCH_UTILS_HPP_