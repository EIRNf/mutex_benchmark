// pthread_lock_shim.cpp — LD_PRELOAD / DYLD_INSERT_LIBRARIES interposer that
// transparently replaces pthread mutexes in unmodified binaries with any
// SoftwareMutex from this repo's benchmark suite (selected via
// MUTEX_SHIM_LOCK=<name>, same names as get_mutex()).
//
// Design (LiTL-style, see "Multicore Locks: The Case Is Not Closed Yet",
// ATC'16):
//
//  * No hash map on the fast path. When a mutex is claimed we overwrite the
//    first 16 bytes of the pthread_mutex_t with {64-bit magic, ShimMutex*}.
//    pthread_mutex_t is >= 40 bytes on glibc and 64 on macOS, so this always
//    fits. Once claimed, the real pthread_mutex_* functions are never called
//    on that address again, so clobbering the bytes is safe. Fast path is a
//    single atomic load + compare.
//
//  * Dense thread ids. SoftwareMutex::lock(tid) needs tids in
//    [0, MUTEX_SHIM_MAX_THREADS). Ids are handed out on a thread's first
//    shim acquisition and recycled at thread exit through a pthread_key
//    destructor, so thread-pool churn does not exhaust the pool. If more
//    threads are *concurrently* live than the pool holds, we abort loudly
//    (a too-large tid would corrupt per-thread lock arrays).
//
//  * Recursion emulation. The wrapper tracks owner + depth, so recursive and
//    errorcheck mutexes (including glibc's static recursive initializer)
//    work without peeking at libc internals, and accidental re-entry can't
//    self-deadlock a non-reentrant SoftwareMutex.
//
//  * Condition variables. A waiter parked in pthread_cond_wait would
//    otherwise sleep while still holding the custom lock => deadlock. We
//    hook cond_wait/timedwait: take a per-wrapper *shadow* real mutex,
//    release the custom lock, wait on the real condvar with the shadow, then
//    re-acquire the custom lock. signal/broadcast serialize on the shadow of
//    the condvar's last-associated mutex, which closes the lost-wakeup
//    window LiTL leaves open (disable with MUTEX_SHIM_COND_STRICT=0).
//
//  * Reentrancy guard. Everything the shim itself triggers (lock
//    constructors calling malloc, the `system`/`cpp_std` locks calling
//    pthread internally, ...) sees a per-thread guard and falls through to
//    the real implementation. Hook order is always:
//    claimed? -> shim; guarded/not-ready? -> real; else filter + claim.
//
//  * Scope filtering (MUTEX_SHIM_SCOPE):
//      all    - claim every claimable mutex (default; maximal coverage)
//      app    - claim only when the first-sight caller's return address lies
//               in the main executable's text (extend with
//               MUTEX_SHIM_TARGET_LIBS=substr,substr)
//      region - claim only mutexes whose *address* lies in a tracked mmap
//               region (MAP_SHARED by default, see MUTEX_SHIM_REGION_FLAGS)
//               or an mbind()-ed range on Linux (NUMA/CXL allocations).
//      registered - claim only mutexes the target registered (below).
//
//  * Registered sites. A target that knows where its synchronization is can
//    call mutex_shim_register(m, "site") right after pthread_mutex_init
//    (found with dlsym, so the target runs without the shim too). The shim
//    claims the mutex then and there, in every scope: the cost of creating
//    the lock is paid where the target creates its mutex (for a database,
//    usually while loading, outside the measured window) rather than on its
//    first acquisition, and without the global claim lock (nothing else can
//    hold a mutex that is being initialized). Stats are kept per site. Tigon
//    registers its record latches as "latch" and its B+-tree node latches as
//    "btree" (apps/tigon_db_bench, common/tigon_lock_sites.h).
//
//  * Site paths (MUTEX_SHIM_SITE_PATH): how a registered mutex reaches its
//    lock, i.e. how many dependent loads an acquisition makes before it
//    touches the lock's first word (each a cache miss when the mutex is cold,
//    and on CXL memory twice as slow as on DRAM):
//      wrapper   - as every mutex claimed on first use: header -> ShimMutex
//                  (owner, recursion depth, shadow mutex, counters) -> the
//                  lock, allocated on its own -> the lock's region, if it has
//                  one. Full pthread semantics. Before 2026-12-01 the only
//                  path.
//      direct    - header = {magic, lock*, owner}: no ShimMutex to allocate,
//                  initialize, or load and write on every acquisition.
//      inline    - the lock is built in the mutex's own bytes after the
//                  magic: no dependent load at all. Only for a lock whose
//                  whole state fits (kInlineBytes: 32 on glibc x86-64) and
//                  whose init() allocates nothing: spin, hard_spin, exp_spin.
//      colocated - direct's header, with the lock (object and the regions its
//                  init() ALLOCATEs) built in storage the target allocated
//                  next to the mutex: mutex_shim_site_storage() says how many
//                  bytes, mutex_shim_register_at() passes them (Tigon: right
//                  after each record's metadata). A mutex registered without
//                  storage goes direct.
//      auto      - the default: inline when the lock fits in the mutex;
//                  otherwise colocated, which is direct for a mutex
//                  registered without storage (user, 2026-12-02: the
//                  cheapest path each lock can take).
//    The paths other than wrapper serve plain mutexes, which is what a site
//    registers (Tigon's latches were pthread spinlocks): no recursion, no
//    condition variables (the shim stops the program if one waits on them),
//    unlocked by the thread that locked (inline does not check). A mutex
//    initialized recursive or errorcheck goes through the wrapper whatever
//    the path. These paths count no acquisitions: the target counts its own
//    (Tigon's site_stats line).
//
//  * Trylock without a native try. SoftwareMutex has no trylock, so the
//    wrapper and direct paths answer a try with the owner word: claim it
//    with a compare-and-swap if it is free (EBUSY if not), then wait in the
//    lock, which is free or about to be. The swap matters when the caller
//    holds another mutex: with a plain read, two threads that each hold one
//    and try the other's can both miss the other's owner store and both
//    wait — a deadlock the wrapper had until 2026-12-01 (seen on arm64).
//
// Environment:
//   MUTEX_SHIM_LOCK=<name>        lock to inject (required; unset = inert)
//   MUTEX_SHIM_MAX_THREADS=N      dense-tid pool / SoftwareMutex::init(N)
//   MUTEX_SHIM_SCOPE=all|app|region|registered
//   MUTEX_SHIM_SITE_PATH=auto|inline|direct|colocated|wrapper   registered
//                                 mutexes (above; default auto)
//   MUTEX_SHIM_TARGET_LIBS=a,b    extra text ranges counted as "app"
//   MUTEX_SHIM_REGION_FLAGS=shared|anon|all
//   MUTEX_SHIM_STATS=1            dump counters at exit
//   MUTEX_SHIM_STATS_FILE=path    stats destination (default stderr)
//   MUTEX_SHIM_LOG=1              log each claim/ignore to stderr
//   MUTEX_SHIM_COND_STRICT=0      LiTL-level condvar handling (see above)
//   MUTEX_SHIM_STRICT=1           abort instead of degrading on shim errors
//   MUTEX_SHIM_FENCE=0            no full fences around claimed locks (below)
//
// Known limitations (documented in README): pthread_rwlock/barrier/spin pass
// through untouched; pthread_mutex_timedlock degrades to a blocking lock;
// trylock on a momentarily-free contended mutex may block briefly (the
// SoftwareMutex interface has no native trylock); cross-thread unlock of a
// claimed mutex returns EPERM; process-shared/robust/priority-protocol
// mutexes are never claimed; statically linked targets can't be intercepted.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <pthread.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#endif

#if defined(__linux__) && __has_include(<numaif.h>)
#include <numaif.h>
#define SHIM_HAVE_NUMAIF 1
#endif

#include "bench_utils.hpp" // mutex_factory() + SoftwareMutex
// The locks a registered mutex can hold in its own bytes (site path inline).
// Their definitions are needed here so the shim calls them directly, without
// the virtual call. (bench_utils.cpp includes the same files.)
#include "spin_lock.hpp"
#include "hardspin_lock.hpp"
#include "exp_spin_lock.cpp"

// ───────────────────────── real-function dispatch ───────────────────────────
// macOS: dyld does not apply __interpose tuples to the interposing image, so
// direct calls from this file already reach libSystem.
// Linux: this .so *defines* the pthread symbols, so internal calls must go
// through dlsym(RTLD_NEXT) pointers.

#ifdef __APPLE__
#define CALL_REAL(name, ...) ::name(__VA_ARGS__)
#else
#define DECL_REAL(ret, name, ...)                                             \
    typedef ret (*fn_##name)(__VA_ARGS__);                                     \
    static fn_##name real_##name = nullptr;

DECL_REAL(int, pthread_mutex_init, pthread_mutex_t*, const pthread_mutexattr_t*)
DECL_REAL(int, pthread_mutex_destroy, pthread_mutex_t*)
DECL_REAL(int, pthread_mutex_lock, pthread_mutex_t*)
DECL_REAL(int, pthread_mutex_trylock, pthread_mutex_t*)
DECL_REAL(int, pthread_mutex_unlock, pthread_mutex_t*)
DECL_REAL(int, pthread_mutex_timedlock, pthread_mutex_t*, const struct timespec*)
DECL_REAL(int, pthread_cond_wait, pthread_cond_t*, pthread_mutex_t*)
DECL_REAL(int, pthread_cond_timedwait, pthread_cond_t*, pthread_mutex_t*, const struct timespec*)
DECL_REAL(int, pthread_cond_signal, pthread_cond_t*)
DECL_REAL(int, pthread_cond_broadcast, pthread_cond_t*)
DECL_REAL(int, pthread_cond_destroy, pthread_cond_t*)
DECL_REAL(void*, mmap, void*, size_t, int, int, int, off_t)
DECL_REAL(int, munmap, void*, size_t)

static std::atomic<bool> g_reals_ready{false};

static void ensure_reals() {
    if (g_reals_ready.load(std::memory_order_acquire)) return;
    // Idempotent; concurrent resolution writes identical values.
    real_pthread_mutex_init      = (fn_pthread_mutex_init)dlsym(RTLD_NEXT, "pthread_mutex_init");
    real_pthread_mutex_destroy   = (fn_pthread_mutex_destroy)dlsym(RTLD_NEXT, "pthread_mutex_destroy");
    real_pthread_mutex_lock      = (fn_pthread_mutex_lock)dlsym(RTLD_NEXT, "pthread_mutex_lock");
    real_pthread_mutex_trylock   = (fn_pthread_mutex_trylock)dlsym(RTLD_NEXT, "pthread_mutex_trylock");
    real_pthread_mutex_unlock    = (fn_pthread_mutex_unlock)dlsym(RTLD_NEXT, "pthread_mutex_unlock");
    real_pthread_mutex_timedlock = (fn_pthread_mutex_timedlock)dlsym(RTLD_NEXT, "pthread_mutex_timedlock");
    real_pthread_cond_wait       = (fn_pthread_cond_wait)dlsym(RTLD_NEXT, "pthread_cond_wait");
    real_pthread_cond_timedwait  = (fn_pthread_cond_timedwait)dlsym(RTLD_NEXT, "pthread_cond_timedwait");
    real_pthread_cond_signal     = (fn_pthread_cond_signal)dlsym(RTLD_NEXT, "pthread_cond_signal");
    real_pthread_cond_broadcast  = (fn_pthread_cond_broadcast)dlsym(RTLD_NEXT, "pthread_cond_broadcast");
    real_pthread_cond_destroy    = (fn_pthread_cond_destroy)dlsym(RTLD_NEXT, "pthread_cond_destroy");
    real_mmap                    = (fn_mmap)dlsym(RTLD_NEXT, "mmap");
    real_munmap                  = (fn_munmap)dlsym(RTLD_NEXT, "munmap");
    g_reals_ready.store(true, std::memory_order_release);
}

#define CALL_REAL(name, ...) (ensure_reals(), real_##name(__VA_ARGS__))
#endif // !__APPLE__

namespace {

// ───────────────────────────── small utilities ──────────────────────────────

__attribute__((format(printf, 1, 2)))
void shim_msg(const char* fmt, ...) {
    // stderr via raw write(): the shim must not take libc FILE locks, which
    // may themselves be interposed pthread mutexes.
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n > sizeof buf) n = (int)sizeof buf;
    ssize_t r = write(2, buf, (size_t)n);
    (void)r;
}

inline void cpu_relax() {
#if defined(__aarch64__)
    __asm__ volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause");
#endif
}

struct ShimSpinLock {
    std::atomic<uint32_t> v{0};
    void lock() {
        while (v.exchange(1, std::memory_order_acquire) != 0) {
            while (v.load(std::memory_order_relaxed) != 0) cpu_relax();
        }
    }
    void unlock() { v.store(0, std::memory_order_release); }
};

// ───────────────────────────── configuration ────────────────────────────────

enum class Scope : uint8_t { All, App, Region, Registered };

const char* scope_name(Scope scope) {
    switch (scope) {
        case Scope::All:        return "all";
        case Scope::App:        return "app";
        case Scope::Region:     return "region";
        case Scope::Registered: return "registered";
    }
    return "?";
}

// How a registered mutex reaches its lock (header comment, "Site paths").
// Auto is resolved to Inline or Colocated when the shim starts.
enum class SitePath : uint8_t { Auto, Inline, Direct, Wrapper, Colocated };
constexpr int kSitePaths = 5;

const char* site_path_name(SitePath path) {
    switch (path) {
        case SitePath::Auto:      return "auto";
        case SitePath::Inline:    return "inline";
        case SitePath::Direct:    return "direct";
        case SitePath::Wrapper:   return "wrapper";
        case SitePath::Colocated: return "colocated";
    }
    return "?";
}

struct Config {
    std::atomic<bool> ready{false};
    std::atomic<bool> claims_allowed{false};
    bool enabled       = false;
    bool stats         = false;
    bool log           = false;
    bool cond_strict   = true;
    bool strict        = false;
    bool fence         = true;
    Scope scope        = Scope::All;
    SitePath site_path = SitePath::Auto;
    int  region_flags  = 0;        // 0=MAP_SHARED, 1=+anon, 2=all mmaps
    uint32_t max_threads = 128;
    char lock_name[64]   = {0};
    // PATH_MAX: the harness's stats paths outgrew 256 bytes on the CXL host
    // (2026-11-30), and a truncated name loses the point's counters.
    char stats_file[PATH_MAX] = {0};
    char target_libs[512] = {0};   // comma-separated substrings
};
Config g_cfg;

// ─────────────────────────── per-thread state (POD) ─────────────────────────
// POD only: no constructors/destructors, so it is safe to touch at any point
// in a thread's life, including during late TLS destruction.

constexpr int kTLIgnoreCache = 64;

struct TLState {
    uint32_t tid_plus1;                       // 0 = no dense id assigned yet
    uint32_t guard;                           // >0: inside shim internals
    // The last mutex this thread initialized recursive or errorcheck: a
    // registration that follows its init must go through the wrapper.
    const void* nonplain_init;
    const void* ignore_cache[kTLIgnoreCache]; // direct-mapped negative cache
};

thread_local TLState t_state
#if defined(__linux__)
    __attribute__((tls_model("initial-exec")))
#endif
    ;

// ───────────────────────────── stats counters ───────────────────────────────

// Site 0 holds the mutexes nobody registered (claimed on first use).
constexpr int kMaxSites = 8;
constexpr size_t kSiteNameLen = 24;

// A thread with a dense id counts in its own slot, with plain increments;
// one without (a loader thread that never locked a claimed mutex) counts in
// the shared atomics, as every thread did before 2026-12-01: when a workload
// inserts rows (TPC-C NewOrder claims millions of latches a second), shared
// counters bounce one cache line between all the inserting threads.
struct alignas(64) ThreadSlot {
    uint64_t acquisitions;      // through the wrapper only
    uint64_t cond_waits;
    uint64_t trylock_busy;
    uint64_t passthrough;
    // Registered mutexes claimed, per site path (index SitePath).
    uint64_t path_claimed[kSitePaths];
    // Per site: mutexes claimed; through the wrapper: acquisitions,
    // acquisitions that found the lock held (stats only; an approximate
    // count of contended acquisitions), busy trylocks.
    uint64_t site_claimed[kMaxSites];
    uint64_t site_acquisitions[kMaxSites];
    uint64_t site_found_held[kMaxSites];
    uint64_t site_trylock_busy[kMaxSites];
};

ThreadSlot* g_slots = nullptr;
// Counts from threads without a dense id (see ThreadSlot).
std::atomic<uint64_t> g_path_claimed[kSitePaths];
std::atomic<uint64_t> g_site_claimed[kMaxSites];
std::atomic<uint64_t> g_passthrough{0};
std::atomic<uint64_t> g_unknown_sites{0};
std::atomic<uint64_t> g_ignored{0};
std::atomic<uint64_t> g_eperm_unlocks{0};

// ───────────────────────────── dense thread ids ─────────────────────────────

ShimSpinLock g_tid_lock;
uint32_t* g_free_tids = nullptr;
uint32_t g_free_top = 0;
std::atomic<uint32_t> g_tids_created{0};
uint32_t g_live_tids = 0;   // guarded by g_tid_lock
uint32_t g_peak_live_tids = 0;
pthread_key_t g_tid_key;

void tid_key_dtor(void* p) {
    uint32_t tid = (uint32_t)(uintptr_t)p - 1;
    g_tid_lock.lock();
    g_free_tids[g_free_top++] = tid;
    g_live_tids--;
    g_tid_lock.unlock();
    t_state.tid_plus1 = 0;
}

__attribute__((noreturn))
void shim_fatal(const char* why) {
    shim_msg("mutex_shim: FATAL: %s\n", why);
    abort();
}

uint32_t acquire_tid_slow() {
    t_state.guard++;
    uint32_t tid = UINT32_MAX;
    g_tid_lock.lock();
    if (g_free_top > 0) tid = g_free_tids[--g_free_top];
    // Threads holding an id at once: what MUTEX_SHIM_MAX_THREADS must cover.
    if (++g_live_tids > g_peak_live_tids) g_peak_live_tids = g_live_tids;
    g_tid_lock.unlock();
    if (tid == UINT32_MAX) {
        uint32_t n = g_tids_created.fetch_add(1, std::memory_order_relaxed);
        if (n >= g_cfg.max_threads) {
            shim_msg("mutex_shim: more than MUTEX_SHIM_MAX_THREADS=%u threads "
                     "are concurrently using claimed mutexes.\n"
                     "mutex_shim: raise MUTEX_SHIM_MAX_THREADS (lock arrays are "
                     "sized by it) and re-run.\n", g_cfg.max_threads);
            shim_fatal("dense thread-id pool exhausted");
        }
        tid = n;
    }
    t_state.tid_plus1 = tid + 1;
    // Registers this thread for id recycling at exit. May allocate; guard is
    // held so any nested pthread calls pass through to the real functions.
    pthread_setspecific(g_tid_key, (void*)(uintptr_t)(tid + 1));
    t_state.guard--;
    return tid;
}

inline uint32_t my_tid() {
    uint32_t t = t_state.tid_plus1;
    return t != 0 ? t - 1 : acquire_tid_slow();
}

// ────────────────── fixed-size lock-free-read pointer table ─────────────────
// Open addressing, linear probing, tombstones. Inserts/erases serialize on a
// spinlock; find() is lock-free. Used for (a) the sticky ignore set
// (pshared/robust/PI mutexes, claim-probe failures) and (b) condvar -> shim
// association for strict signal handling. Never grows: on overflow the shim
// degrades safely (stops claiming / falls back to plain signal).

struct PtrTable {
    struct Entry {
        std::atomic<uintptr_t> key;
        std::atomic<void*> val;
    };
    static constexpr uintptr_t kTomb = ~(uintptr_t)0;

    Entry* e = nullptr;
    size_t mask = 0;
    size_t used = 0; // guarded by mu
    ShimSpinLock mu;

    void init(size_t cap_pow2) {
        e = (Entry*)calloc(cap_pow2, sizeof(Entry));
        mask = cap_pow2 - 1;
    }
    static size_t hash(const void* p) {
        uintptr_t x = (uintptr_t)p;
        x ^= x >> 12;
        x *= (uintptr_t)0x9E3779B97F4A7C15ull;
        x ^= x >> 29;
        return (size_t)x;
    }
    void* find(const void* k) const {
        if (e == nullptr) return nullptr;
        size_t i = hash(k) & mask;
        for (size_t n = 0; n <= mask; n++, i = (i + 1) & mask) {
            uintptr_t kk = e[i].key.load(std::memory_order_acquire);
            if (kk == 0) return nullptr;
            if (kk == (uintptr_t)k) return e[i].val.load(std::memory_order_acquire);
        }
        return nullptr;
    }
    bool insert(const void* k, void* v) {
        if (e == nullptr) return false;
        mu.lock();
        if (used * 4 >= (mask + 1) * 3) { mu.unlock(); return false; }
        size_t i = hash(k) & mask;
        size_t tomb = SIZE_MAX;
        for (size_t n = 0; n <= mask; n++, i = (i + 1) & mask) {
            uintptr_t kk = e[i].key.load(std::memory_order_relaxed);
            if (kk == (uintptr_t)k) {
                e[i].val.store(v, std::memory_order_release);
                mu.unlock();
                return true;
            }
            if (kk == kTomb) {
                if (tomb == SIZE_MAX) tomb = i;
                continue;
            }
            if (kk == 0) {
                size_t slot = (tomb != SIZE_MAX) ? tomb : i;
                e[slot].val.store(v, std::memory_order_release);
                e[slot].key.store((uintptr_t)k, std::memory_order_release);
                used++;
                mu.unlock();
                return true;
            }
        }
        mu.unlock();
        return false;
    }
    void erase(const void* k) {
        // Every pthread_mutex_init erases its address (address reuse), so
        // look first, without the lock: an absent key costs no shared write.
        // Until 2026-12-01 every init in the process took this spinlock.
        if (find(k) == nullptr) return;
        mu.lock();
        size_t i = hash(k) & mask;
        for (size_t n = 0; n <= mask; n++, i = (i + 1) & mask) {
            uintptr_t kk = e[i].key.load(std::memory_order_relaxed);
            if (kk == 0) break;
            if (kk == (uintptr_t)k) {
                e[i].key.store(kTomb, std::memory_order_release);
                break;
            }
        }
        mu.unlock();
    }
};

PtrTable g_ignore_set; // mutex addr -> (void*)1
PtrTable g_cond_map;   // condvar addr -> ShimMutex*

inline bool tl_ignored(const void* m) {
    return t_state.ignore_cache[(PtrTable::hash(m) >> 8) & (kTLIgnoreCache - 1)] == m;
}
inline void tl_ignore_add(const void* m) {
    t_state.ignore_cache[(PtrTable::hash(m) >> 8) & (kTLIgnoreCache - 1)] = m;
}

// ─────────────────────────── app text-range filter ──────────────────────────

struct Range { uintptr_t lo, hi; };
constexpr int kMaxAppRanges = 64;
Range g_app_ranges[kMaxAppRanges];
int g_app_nranges = 0;

bool target_libs_match(const char* path) {
    if (g_cfg.target_libs[0] == 0 || path == nullptr) return false;
    char buf[sizeof g_cfg.target_libs];
    memcpy(buf, g_cfg.target_libs, sizeof buf);
    char* save = nullptr;
    for (char* tok = strtok_r(buf, ",", &save); tok != nullptr;
         tok = strtok_r(nullptr, ",", &save)) {
        if (*tok != 0 && strstr(path, tok) != nullptr) return true;
    }
    return false;
}

void add_app_range(uintptr_t lo, uintptr_t hi) {
    if (g_app_nranges < kMaxAppRanges && lo < hi) {
        g_app_ranges[g_app_nranges++] = Range{lo, hi};
    }
}

#ifdef __APPLE__
void init_app_ranges() {
    uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n; i++) {
        const struct mach_header* mh = _dyld_get_image_header(i);
        const char* name = _dyld_get_image_name(i);
        if (mh == nullptr) continue;
        bool is_main = mh->filetype == MH_EXECUTE;
        if (!is_main && !target_libs_match(name)) continue;
        unsigned long size = 0;
        uint8_t* seg = getsegmentdata((const struct mach_header_64*)mh, "__TEXT", &size);
        if (seg != nullptr && size > 0) {
            add_app_range((uintptr_t)seg, (uintptr_t)seg + size);
        }
    }
}
#else
void init_app_ranges() {
    char exe[512];
    ssize_t en = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[en > 0 ? en : 0] = 0;

    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) return;

    char chunk[4096];
    char line[1024];
    size_t lp = 0;
    ssize_t rd;
    while ((rd = read(fd, chunk, sizeof chunk)) > 0) {
        for (ssize_t i = 0; i < rd; i++) {
            char c = chunk[i];
            if (c != '\n' && lp < sizeof line - 1) {
                line[lp++] = c;
                continue;
            }
            line[lp] = 0;
            lp = 0;
            // "lo-hi perms offset dev inode      path"
            char* dash = strchr(line, '-');
            char* sp1 = dash ? strchr(dash, ' ') : nullptr;
            if (dash == nullptr || sp1 == nullptr) continue;
            if (sp1[1] == 0 || sp1[3] != 'x') continue; // want r?xp
            const char* path = strchr(sp1, '/');
            if (path == nullptr) continue;
            bool is_exe = en > 0 && strcmp(path, exe) == 0;
            if (!is_exe && !target_libs_match(path)) continue;
            uintptr_t lo = strtoull(line, nullptr, 16);
            uintptr_t hi = strtoull(dash + 1, nullptr, 16);
            add_app_range(lo, hi);
        }
    }
    close(fd);
}
#endif

inline bool ip_in_app(const void* ip) {
    uintptr_t p = (uintptr_t)ip;
    for (int i = 0; i < g_app_nranges; i++) {
        if (p >= g_app_ranges[i].lo && p < g_app_ranges[i].hi) return true;
    }
    return false;
}

// ───────────────────────── tracked memory regions ───────────────────────────

constexpr int kMaxRegions = 512;
ShimSpinLock g_region_lock;
Range g_regions[kMaxRegions];
int g_nregions = 0;

void add_region(void* addr, size_t len) {
    if (addr == nullptr || len == 0) return;
    g_region_lock.lock();
    if (g_nregions < kMaxRegions) {
        g_regions[g_nregions++] = Range{(uintptr_t)addr, (uintptr_t)addr + len};
    }
    g_region_lock.unlock();
}

void remove_region(void* addr, size_t len) {
    uintptr_t lo = (uintptr_t)addr, hi = lo + len;
    g_region_lock.lock();
    for (int i = 0; i < g_nregions; i++) {
        Range& r = g_regions[i];
        if (r.hi <= lo || r.lo >= hi) continue;      // no overlap
        if (r.lo >= lo && r.hi <= hi) {              // fully covered: drop
            r = g_regions[--g_nregions];
            i--;
        } else if (r.lo < lo && r.hi > hi) {         // split
            uintptr_t old_hi = r.hi;
            r.hi = lo;
            if (g_nregions < kMaxRegions) {
                g_regions[g_nregions++] = Range{hi, old_hi};
            }
        } else if (r.lo < lo) {                      // trim tail
            r.hi = lo;
        } else {                                     // trim head
            r.lo = hi;
        }
    }
    g_region_lock.unlock();
}

bool addr_in_region(const void* p) {
    uintptr_t a = (uintptr_t)p;
    bool hit = false;
    g_region_lock.lock();
    for (int i = 0; i < g_nregions; i++) {
        if (a >= g_regions[i].lo && a < g_regions[i].hi) { hit = true; break; }
    }
    g_region_lock.unlock();
    return hit;
}

// ─────────────────────────── the mutex wrapper ──────────────────────────────

constexpr uint64_t kClaimMagic = 0x51C0FFEEB10C4ED5ull;

struct ClaimedHeader {
    uint64_t magic;
    struct ShimMutex* shim;
};
static_assert(sizeof(ClaimedHeader) <= sizeof(pthread_mutex_t),
              "pthread_mutex_t too small to claim");

struct ShimMutex {
    SoftwareMutex* impl = nullptr;
    std::atomic<uint32_t> owner_plus1{0}; // dense tid + 1; 0 = unowned
    uint32_t depth = 0;                   // recursion depth, owner-only
    uint32_t site = 0;                    // registered site; 0 = none
    uint64_t acquisitions = 0;            // updated while holding the lock
    pthread_mutex_t shadow;               // real mutex for the condvar protocol
};

// Site paths direct and colocated: the header is the whole wrapper. The
// owner shares the mutex's cache line, which the target's critical section
// usually writes anyway (Tigon's record latch sits next to the record's 2PL
// word). Colocated differs only in where the lock was built, which matters
// when it is destroyed, so both take the same acquisition path.
constexpr uint64_t kDirectMagic = 0x51C0FFEED12EC700ull;

struct DirectHeader {
    uint64_t magic;
    SoftwareMutex* impl;
    std::atomic<uint32_t> owner_plus1; // dense tid + 1; 0 = free (direct_try)
    uint32_t storage_bytes;            // colocated: the target's storage, else 0
    void* storage;                     //   (the lock lives there; never freed)
};
static_assert(sizeof(DirectHeader) <= sizeof(pthread_mutex_t),
              "pthread_mutex_t too small for a direct claim");

// Site path inline: the lock object itself follows the magic.
constexpr uint64_t kInlineMagic = 0x51C0FFEE1A11E000ull;
constexpr size_t kInlineOffset = sizeof(uint64_t);
constexpr size_t kInlineBytes = sizeof(pthread_mutex_t) - kInlineOffset;

template <class T>
constexpr bool kFitsInline = sizeof(T) <= kInlineBytes && alignof(T) <= kInlineOffset;

enum class InlineKind : uint8_t { None, Spin, HardSpin, ExpSpin };

// The inline lock for `name`, or None if that lock cannot live in a
// pthread_mutex_t on this platform: its object must fit and its init() must
// allocate nothing. Keep in step with INLINE_LOCKS in scripts/shim.py.
InlineKind inline_kind_for(const char* name) {
    if (strcmp(name, "spin") == 0) {
        return kFitsInline<SpinLock> ? InlineKind::Spin : InlineKind::None;
    }
    if (strcmp(name, "hard_spin") == 0) {
        return kFitsInline<HardSpinLock> ? InlineKind::HardSpin : InlineKind::None;
    }
    if (strcmp(name, "exp_spin") == 0) {
        return kFitsInline<ExponentialSpinLock> ? InlineKind::ExpSpin : InlineKind::None;
    }
    return InlineKind::None;
}

// Set when the shim starts, if registered mutexes go inline.
InlineKind g_inline_kind = InlineKind::None;

enum class InlineOp : uint8_t { Lock, TryLock, Unlock, Destroy };

template <class T>
inline T* inline_object(pthread_mutex_t* m) {
    return std::launder(reinterpret_cast<T*>(reinterpret_cast<char*>(m) + kInlineOffset));
}

template <class T>
void inline_build(pthread_mutex_t* m) {
    if constexpr (kFitsInline<T>) {
        T* lock = ::new (static_cast<void*>(reinterpret_cast<char*>(m) + kInlineOffset)) T();
        lock->init(g_cfg.max_threads);
    }
}

// Qualified calls: the lock's own code, called directly, not through its
// vtable. These locks ignore the thread id, so their users need none.
template <class T>
inline bool inline_apply(pthread_mutex_t* m, InlineOp op) {
    T* lock = inline_object<T>(m);
    switch (op) {
        case InlineOp::Lock:    lock->T::lock(0); return true;
        case InlineOp::TryLock: return lock->T::trylock(0);
        case InlineOp::Unlock:  lock->T::unlock(0); return true;
        case InlineOp::Destroy: lock->T::destroy(); lock->~T(); return true;
    }
    return false;
}

// `op` on the inline lock in `m`. The kind is the same for every mutex of
// the run, so this switch is a branch the CPU always predicts.
__attribute__((always_inline))
inline bool inline_op(pthread_mutex_t* m, InlineOp op) {
    switch (g_inline_kind) {
        case InlineKind::Spin:     return inline_apply<SpinLock>(m, op);
        case InlineKind::HardSpin: return inline_apply<HardSpinLock>(m, op);
        case InlineKind::ExpSpin:  return inline_apply<ExponentialSpinLock>(m, op);
        case InlineKind::None:     break;
    }
    return false;
}

inline uint64_t header_magic(const pthread_mutex_t* m) {
    return __atomic_load_n(reinterpret_cast<const uint64_t*>(m), __ATOMIC_ACQUIRE);
}

inline bool is_site_claim(uint64_t magic) {
    return magic == kDirectMagic || magic == kInlineMagic;
}

// ───────────────────────────── registered sites ─────────────────────────────

ShimSpinLock g_site_lock;
char g_site_names[kMaxSites][kSiteNameLen] = {"unregistered"};
std::atomic<int> g_nsites{1};

// The index of a site name, added on first use; 0 when the table is full.
uint32_t site_index(const char* name) {
    if (name == nullptr || *name == 0) return 0;
    int n = g_nsites.load(std::memory_order_acquire);
    for (int i = 1; i < n; i++) {
        if (strncmp(g_site_names[i], name, kSiteNameLen - 1) == 0) return (uint32_t)i;
    }
    g_site_lock.lock();
    n = g_nsites.load(std::memory_order_relaxed);
    for (int i = 1; i < n; i++) {
        if (strncmp(g_site_names[i], name, kSiteNameLen - 1) == 0) {
            g_site_lock.unlock();
            return (uint32_t)i;
        }
    }
    uint32_t index = 0;
    if (n < kMaxSites) {
        strncpy(g_site_names[n], name, kSiteNameLen - 1);
        g_nsites.store(n + 1, std::memory_order_release);
        index = (uint32_t)n;
    } else {
        g_unknown_sites.fetch_add(1, std::memory_order_relaxed);
    }
    g_site_lock.unlock();
    return index;
}

inline ShimMutex* lookup(pthread_mutex_t* m) {
    if (((uintptr_t)m & 7) != 0) return nullptr;
    ClaimedHeader* h = reinterpret_cast<ClaimedHeader*>(m);
    if (__atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) == kClaimMagic) {
        return h->shim;
    }
    return nullptr;
}

ShimSpinLock g_claim_lock;

void disable_claims(const char* why) {
    g_cfg.claims_allowed.store(false, std::memory_order_release);
    shim_msg("mutex_shim: WARNING: %s — no further mutexes will be claimed; "
             "the target now runs (partly) on real pthread mutexes.\n", why);
    if (g_cfg.strict) shim_fatal(why);
}

// The MUTEX_SHIM_LOCK entry of bench_utils' lock table, looked up on the
// first claim (by then the table is built: its translation unit initializes
// first). nullptr (and no further claims) if there is no such lock.
std::atomic<const MutexKind*> g_kind{nullptr};

const MutexKind* lock_kind() {
    const MutexKind* kind = g_kind.load(std::memory_order_acquire);
    if (kind == nullptr) {
        kind = mutex_kind(g_cfg.lock_name);
        if (kind == nullptr) {
            disable_claims("MUTEX_SHIM_LOCK did not name a known lock");
            return nullptr;
        }
        g_kind.store(kind, std::memory_order_release);
    }
    return kind;
}

// A new, initialized lock of the MUTEX_SHIM_LOCK kind, on the heap.
SoftwareMutex* new_lock() {
    const MutexKind* kind = lock_kind();
    if (kind == nullptr) return nullptr;
    SoftwareMutex* impl = kind->make();
    impl->init(g_cfg.max_threads);
    return impl;
}

// ── Site path colocated: the lock built in the target's storage ──
// The lock object first (its vtable pointer then shares the mutex's cache
// line when the target puts the storage right after the mutex's line-mates),
// then each region its init() ALLOCATEs, laid out by LockStorageArena
// (lib/utils/lock_storage.hpp). Storage must be 8-byte aligned.
constexpr size_t kStorageAlign = 8;

inline size_t colocated_object_align(const MutexKind* kind) {
    return kind->align > kStorageAlign ? kind->align : kStorageAlign;
}

// The bytes one lock needs, whatever the storage's position in its cache
// line: the lock is built once per 8-byte offset from a line boundary,
// recording what each build would take. 0 if the lock cannot be built.
size_t measure_colocated_bytes() {
    const MutexKind* kind = lock_kind();
    if (kind == nullptr) return 0;
    size_t worst = 0;
    for (size_t misalignment = 0; misalignment < LockStorageArena::kLine;
         misalignment += kStorageAlign) {
        LockStorageArena arena = LockStorageArena::measure(misalignment);
        arena.take(kind->size, colocated_object_align(kind));
        void* object = nullptr;
        if (posix_memalign(&object, colocated_object_align(kind), kind->size) != 0) {
            return 0;
        }
        SoftwareMutex* lock = kind->place(object);
        t_lock_storage = &arena; // count init()'s regions; the heap serves them
        lock->init(g_cfg.max_threads);
        t_lock_storage = nullptr;
        lock->destroy();
        lock->~SoftwareMutex();
        free(object);
        size_t bytes = arena.offset - misalignment;
        if (bytes > worst) worst = bytes;
    }
    return worst;
}

// What mutex_shim_site_storage() answers: the measured size when the path is
// colocated, else 0. Measured on the first call (the target's, after every
// constructor has run), under a spinlock: the target may ask from several
// threads at once.
std::atomic<size_t> g_colocated_bytes{0};
std::atomic<bool> g_colocated_measured{false};
ShimSpinLock g_measure_lock;

size_t colocated_bytes() {
    if (g_colocated_measured.load(std::memory_order_acquire)) {
        return g_colocated_bytes.load(std::memory_order_relaxed);
    }
    g_measure_lock.lock();
    if (!g_colocated_measured.load(std::memory_order_relaxed)) {
        size_t bytes = 0;
        if (g_cfg.site_path == SitePath::Colocated && g_cfg.enabled) {
            t_state.guard++; // a lock's init() may call pthread functions
            bytes = measure_colocated_bytes();
            t_state.guard--;
        }
        g_colocated_bytes.store(bytes, std::memory_order_relaxed);
        g_colocated_measured.store(true, std::memory_order_release);
    }
    g_measure_lock.unlock();
    return g_colocated_bytes.load(std::memory_order_relaxed);
}

// Regions that did not fit the storage and went to the heap (should be 0:
// the storage is measured with the same layout).
std::atomic<uint64_t> g_colocated_spills{0};

void delete_lock(SoftwareMutex* impl) {
    impl->destroy();
#if defined(__linux__) && defined(hardware_cxl)
    numa_delete(impl);
#else
    delete impl;
#endif
}

// One more mutex claimed at `site`; `path` for a registered one.
void count_claim(uint32_t site, SitePath path, bool registered) {
    uint32_t t = t_state.tid_plus1;
    if (t != 0) {
        ThreadSlot& slot = g_slots[t - 1];
        slot.site_claimed[site]++;
        if (registered) slot.path_claimed[(int)path]++;
    } else {
        g_site_claimed[site].fetch_add(1, std::memory_order_relaxed);
        if (registered) g_path_claimed[(int)path].fetch_add(1, std::memory_order_relaxed);
    }
}

void log_claim(pthread_mutex_t* m, uint32_t site, SitePath path) {
    if (g_cfg.log) shim_msg("mutex_shim: claimed mutex %p (site %s, %s)\n",
                            (void*)m, g_site_names[site], site_path_name(path));
}

// Build the wrapper and its lock and write the claim header over `m`.
// Returns nullptr (and stops further claims) if the lock cannot be built.
ShimMutex* install_claim(pthread_mutex_t* m, uint32_t site) {
    SoftwareMutex* impl = new_lock();
    if (impl == nullptr) return nullptr;
    ShimMutex* sm = new ShimMutex();
    sm->impl = impl;
    sm->site = site;
    CALL_REAL(pthread_mutex_init, &sm->shadow, nullptr);
    ClaimedHeader* h = reinterpret_cast<ClaimedHeader*>(m);
    h->shim = sm;
    __atomic_store_n(&h->magic, kClaimMagic, __ATOMIC_RELEASE);
    log_claim(m, site, SitePath::Wrapper);
    return sm;
}

void write_direct_header(pthread_mutex_t* m, SoftwareMutex* impl, void* storage,
                         size_t storage_bytes) {
    DirectHeader* h = reinterpret_cast<DirectHeader*>(m);
    h->impl = impl;
    ::new (static_cast<void*>(&h->owner_plus1)) std::atomic<uint32_t>(0);
    h->storage_bytes = (uint32_t)storage_bytes;
    h->storage = storage;
    __atomic_store_n(&h->magic, kDirectMagic, __ATOMIC_RELEASE);
}

// Site path direct: the lock, and {magic, lock*, owner} over `m`.
bool install_direct(pthread_mutex_t* m, uint32_t site) {
    SoftwareMutex* impl = new_lock();
    if (impl == nullptr) return false;
    write_direct_header(m, impl, nullptr, 0);
    log_claim(m, site, SitePath::Direct);
    return true;
}

// Site path colocated: the lock built in `storage` (at least
// colocated_bytes(), 8-byte aligned), and the direct header over `m`.
bool install_colocated(pthread_mutex_t* m, uint32_t site, void* storage, size_t bytes) {
    const MutexKind* kind = lock_kind();
    if (kind == nullptr) return false;
    memset(storage, 0, bytes); // as the heap's fresh pages, for every lock alike
    LockStorageArena arena = LockStorageArena::place(storage, bytes);
    void* object = arena.take(kind->size, colocated_object_align(kind));
    if (object == nullptr) return false;
    SoftwareMutex* impl = kind->place(object);
    t_lock_storage = &arena;
    impl->init(g_cfg.max_threads);
    t_lock_storage = nullptr;
    if (arena.spilled != 0) g_colocated_spills.fetch_add(arena.spilled, std::memory_order_relaxed);
    write_direct_header(m, impl, storage, bytes);
    log_claim(m, site, SitePath::Colocated);
    return true;
}

// Destroy a direct or colocated claim's lock: a colocated one is destroyed in
// place, and its regions, in the target's storage, are not freed.
void destroy_direct_lock(DirectHeader* h) {
    if (h->storage == nullptr) {
        delete_lock(h->impl);
        return;
    }
    LockStorageArena arena = LockStorageArena::place(h->storage, h->storage_bytes);
    t_lock_storage = &arena;
    h->impl->destroy();
    h->impl->~SoftwareMutex();
    t_lock_storage = nullptr;
}

// Site path inline: the lock built in `m` itself, after the magic.
bool install_inline(pthread_mutex_t* m, uint32_t site) {
    switch (g_inline_kind) {
        case InlineKind::Spin:     inline_build<SpinLock>(m); break;
        case InlineKind::HardSpin: inline_build<HardSpinLock>(m); break;
        case InlineKind::ExpSpin:  inline_build<ExponentialSpinLock>(m); break;
        case InlineKind::None:     return false;
    }
    __atomic_store_n(reinterpret_cast<uint64_t*>(m), kInlineMagic, __ATOMIC_RELEASE);
    log_claim(m, site, SitePath::Inline);
    return true;
}

// Undo a direct or inline claim (pthread_mutex_destroy, or re-init over a
// live claim). No claim lock: registered mutexes are never claimed on first
// use, and destroying a mutex while another thread uses it is the target's
// bug, as with any pthread mutex.
void release_site_claim(pthread_mutex_t* m, uint64_t magic) {
    __atomic_store_n(reinterpret_cast<uint64_t*>(m), 0, __ATOMIC_RELEASE);
    t_state.guard++;
    if (magic == kDirectMagic) {
        destroy_direct_lock(reinterpret_cast<DirectHeader*>(m));
    } else {
        inline_op(m, InlineOp::Destroy);
    }
    t_state.guard--;
}

// Claim `m`, i.e. install a ShimMutex over it. Returns nullptr if the mutex
// must stay on the real implementation (already ignored, currently held via
// the real path, or lock construction failed).
ShimMutex* try_claim(pthread_mutex_t* m) {
    if (((uintptr_t)m & 7) != 0) return nullptr;
    t_state.guard++;
    ShimMutex* result = nullptr;
    g_claim_lock.lock();

    ClaimedHeader* h = reinterpret_cast<ClaimedHeader*>(m);
    if (__atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) == kClaimMagic) {
        result = h->shim; // raced with another claimer: fine
    } else if (g_ignore_set.find(m) != nullptr) {
        result = nullptr;
    } else {
        // Probe: if the mutex is currently locked through the real path
        // (taken before the shim was ready, or from guarded shim internals),
        // claiming it now would let two owners coexist. Leave it real.
        int rc = CALL_REAL(pthread_mutex_trylock, m);
        if (rc == 0) CALL_REAL(pthread_mutex_unlock, m);
        if (rc == EBUSY) {
            if (!g_ignore_set.insert(m, (void*)1)) {
                disable_claims("ignore table full");
            }
            g_ignored.fetch_add(1, std::memory_order_relaxed);
        } else {
            result = install_claim(m, 0);
            if (result != nullptr) count_claim(0, SitePath::Wrapper, false);
        }
    }

    g_claim_lock.unlock();
    t_state.guard--;
    return result;
}

// Undo a claim (pthread_mutex_destroy, or re-init over a claimed mutex).
// The ShimMutex itself (and its shadow) is intentionally leaked: a concurrent
// strict cond_signal may still dereference it, and the impl is the only
// meaningful memory consumer.
void release_claim(pthread_mutex_t* m, ShimMutex* sm) {
    t_state.guard++;
    g_claim_lock.lock();
    ClaimedHeader* h = reinterpret_cast<ClaimedHeader*>(m);
    if (__atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) == kClaimMagic && h->shim == sm) {
        __atomic_store_n(&h->magic, 0, __ATOMIC_RELEASE);
        if (sm->impl != nullptr) {
            delete_lock(sm->impl);
            sm->impl = nullptr;
        }
    }
    g_claim_lock.unlock();
    t_state.guard--;
}

// ───────────────────────── lock/unlock on a claim ───────────────────────────

// The repo's locks were first validated under a benchmark whose critical
// sections called Fence() themselves, so some implementations lean on those
// fences instead of carrying acquire and release on their handoff path
// (a plain volatile handoff flag is fine on x86/TSO but loses
// critical-section writes on arm64). By default the shim reproduces
// that discipline: a full fence after acquiring and before releasing. Since
// 2026-11-23 the benchmark's critical section is fence-free and most locks
// pass without it (inventory/fence_check.toml); the harness runs those with
// MUTEX_SHIM_FENCE=0, so the shim adds no barrier and hides no fence bug.
inline void acquire_side_fence() {
    if (g_cfg.fence) std::atomic_thread_fence(std::memory_order_seq_cst);
}
inline void release_side_fence() {
    if (g_cfg.fence) std::atomic_thread_fence(std::memory_order_seq_cst);
}

// Per-thread counters for one acquisition of `sm`.
inline void count_acquisition(ShimMutex* sm, uint32_t me, bool found_held) {
    ThreadSlot& slot = g_slots[me - 1];
    slot.acquisitions++;
    slot.site_acquisitions[sm->site]++;
    if (found_held) slot.site_found_held[sm->site]++;
}

int shim_lock_acquire(ShimMutex* sm) {
    uint32_t me = my_tid() + 1;
    uint32_t owner = sm->owner_plus1.load(std::memory_order_relaxed);
    if (owner == me) {
        sm->depth++; // recursion emulation
        return 0;
    }
    t_state.guard++;
    sm->impl->lock(me - 1);
    t_state.guard--;
    acquire_side_fence();
    // Release: ordered before this thread's next try's compare-and-swap
    // (shim_trylock), so a thread that holds this mutex and tries another is
    // seen as the owner here.
    sm->owner_plus1.store(me, std::memory_order_release);
    sm->depth = 1;
    sm->acquisitions++;
    count_acquisition(sm, me, owner != 0);
    return 0;
}

// The owner word stands in for a native try (header comment, "Trylock
// without a native try"): claim it with a compare-and-swap, not a plain read,
// so two threads that each hold one mutex and try the other's cannot both see
// it free and both wait in the lock. The swap that wins can still wait
// briefly in lock(): a lock() caller may hold the lock without having written
// its id yet (it then overwrites ours, so ours is written again). Until
// 2026-12-01 this read the owner with a plain load; see LOCK_PERFORMANCE_PLAN.md,
// "The wrapper's try can deadlock two nested holders".
int shim_trylock(ShimMutex* sm) {
    uint32_t me = my_tid() + 1;
    uint32_t cur = sm->owner_plus1.load(std::memory_order_relaxed);
    if (cur == me) {
        sm->depth++;
        return 0;
    }
    if (cur != 0 || !sm->owner_plus1.compare_exchange_strong(cur, me, std::memory_order_seq_cst,
                                                             std::memory_order_relaxed)) {
        g_slots[me - 1].trylock_busy++;
        g_slots[me - 1].site_trylock_busy[sm->site]++;
        return EBUSY;
    }
    t_state.guard++;
    sm->impl->lock(me - 1);
    t_state.guard--;
    acquire_side_fence();
    sm->owner_plus1.store(me, std::memory_order_release);
    sm->depth = 1;
    sm->acquisitions++;
    count_acquisition(sm, me, false);
    return 0;
}

int non_owner_unlock() {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
        shim_msg("mutex_shim: WARNING: unlock of a claimed mutex by a "
                 "non-owner thread (app uses cross-thread unlock?) — "
                 "returning EPERM.\n");
    }
    g_eperm_unlocks.fetch_add(1, std::memory_order_relaxed);
    return EPERM;
}

int shim_unlock(ShimMutex* sm) {
    uint32_t me = t_state.tid_plus1; // never locked anything => can't own
    if (me == 0 || sm->owner_plus1.load(std::memory_order_relaxed) != me) {
        return non_owner_unlock();
    }
    if (--sm->depth > 0) return 0;
    sm->owner_plus1.store(0, std::memory_order_relaxed);
    release_side_fence();
    t_state.guard++;
    sm->impl->unlock(me - 1);
    t_state.guard--;
    return 0;
}

// ──────────────── lock/unlock on a direct or inline claim ────────────────────
// No recursion, no counters, no owner check on inline (as a spinlock).

inline int inline_acquire(pthread_mutex_t* m) {
    inline_op(m, InlineOp::Lock);
    acquire_side_fence();
    return 0;
}

inline int inline_try(pthread_mutex_t* m) {
    if (!inline_op(m, InlineOp::TryLock)) return EBUSY;
    acquire_side_fence();
    return 0;
}

inline int inline_release(pthread_mutex_t* m) {
    release_side_fence();
    inline_op(m, InlineOp::Unlock);
    return 0;
}

// The guard around the lock's own calls: a lock built on a pthread mutex
// (system) or one that allocates must reach the real functions.
inline int direct_acquire(DirectHeader* h) {
    uint32_t me = my_tid() + 1;
    t_state.guard++;
    h->impl->lock(me - 1);
    t_state.guard--;
    acquire_side_fence();
    // Release: ordered before this thread's next direct_try (see there).
    h->owner_plus1.store(me, std::memory_order_release);
    return 0;
}

// The locks have no native trylock, so the owner word stands in for "held".
// Claiming it with a compare-and-swap (not just reading it) matters when the
// caller already holds another mutex, as the B+-tree does when it tries the
// next node: a plain load could miss the other thread's owner store, still
// in its store buffer, and two threads that each hold one mutex and try the
// other's would both see it free and both wait in lock() — a deadlock. The
// swap orders this thread's earlier owner store before its read, so at least
// one of them sees the other and backs off. A swap that wins can still wait
// briefly in lock(): a lock() caller may hold the lock and not yet have
// written its id, and then overwrites ours, so we write it again. (The
// wrapper's shim_trylock does the same since 2026-12-01.)
inline int direct_try(DirectHeader* h) {
    uint32_t me = my_tid() + 1;
    if (h->owner_plus1.load(std::memory_order_relaxed) != 0) return EBUSY;
    uint32_t free_owner = 0;
    if (!h->owner_plus1.compare_exchange_strong(free_owner, me, std::memory_order_seq_cst,
                                                std::memory_order_relaxed)) {
        return EBUSY;
    }
    t_state.guard++;
    h->impl->lock(me - 1);
    t_state.guard--;
    acquire_side_fence();
    h->owner_plus1.store(me, std::memory_order_release);
    return 0;
}

inline int direct_release(DirectHeader* h) {
    uint32_t me = t_state.tid_plus1;
    if (me == 0 || h->owner_plus1.load(std::memory_order_relaxed) != me) {
        return non_owner_unlock();
    }
    h->owner_plus1.store(0, std::memory_order_relaxed);
    release_side_fence();
    t_state.guard++;
    h->impl->unlock(me - 1);
    t_state.guard--;
    return 0;
}

// ───────────────────────────── hook bodies ──────────────────────────────────

inline bool shim_active() {
    return g_cfg.ready.load(std::memory_order_acquire) &&
           g_cfg.enabled &&
           g_cfg.claims_allowed.load(std::memory_order_relaxed);
}

// A lock or unlock the target makes on a mutex the shim leaves alone. Not
// counted: the shim's own calls (guarded), such as `system` taking its
// internal glibc mutex, which until 2026-12-01 added a shared atomic
// increment to every one of its acquisitions.
inline void count_passthrough() {
    if (!g_cfg.stats || t_state.guard != 0) return;
    uint32_t t = t_state.tid_plus1;
    if (t != 0) {
        g_slots[t - 1].passthrough++;
    } else {
        g_passthrough.fetch_add(1, std::memory_order_relaxed);
    }
}

bool filter_claimable(pthread_mutex_t* m, const void* caller) {
    switch (g_cfg.scope) {
        case Scope::All:        return true;
        case Scope::App:        return ip_in_app(caller);
        case Scope::Region:     return addr_in_region(m);
        case Scope::Registered: return false; // claimed when registered
    }
    return false;
}

// mutex_shim_register(): claim a mutex the target just initialized and
// count it under `site`, through the site path (MUTEX_SHIM_SITE_PATH). Not
// under the global claim lock: a mutex being initialized cannot also be in
// use, and loading a database registers millions of them from several
// threads. A mutex initialized process-shared, robust or priority-protocol
// is not claimed (as on first use); one initialized recursive or errorcheck
// goes through the wrapper, the only path that emulates those types. On the
// colocated path, a mutex registered without storage (or with too little, or
// misaligned) goes direct.
int register_mutex(pthread_mutex_t* m, const char* site, void* storage, size_t bytes) {
    if (((uintptr_t)m & 7) != 0 || t_state.guard != 0 || !shim_active()) return 0;
    uint64_t magic = header_magic(m);
    if (magic == kClaimMagic || is_site_claim(magic)) return 0; // already claimed
    if (g_ignore_set.find(m) != nullptr) return 0;
    SitePath path = g_cfg.site_path;
    if (t_state.nonplain_init == m) path = SitePath::Wrapper;
    if (path == SitePath::Colocated &&
        (storage == nullptr || ((uintptr_t)storage & (kStorageAlign - 1)) != 0 ||
         bytes == 0 || bytes < colocated_bytes())) {
        path = SitePath::Direct;
    }
    t_state.guard++;
    uint32_t index = site_index(site);
    bool claimed = false;
    switch (path) {
        case SitePath::Inline:    claimed = install_inline(m, index); break;
        case SitePath::Direct:    claimed = install_direct(m, index); break;
        case SitePath::Colocated: claimed = install_colocated(m, index, storage, bytes); break;
        default:                  claimed = install_claim(m, index) != nullptr; break;
    }
    if (claimed) count_claim(index, path, true);
    t_state.guard--;
    return claimed ? 1 : 0;
}

enum class AcqOp { Lock, Try, Timed };

int hook_mutex_acquire(pthread_mutex_t* m, const void* caller, AcqOp op,
                       const struct timespec* ts) {
    ShimMutex* sm = nullptr;
    if (((uintptr_t)m & 7) == 0) {
        // The registered paths first: they are what an experiment measures.
        // Timed degrades to a blocking lock on every path (documented).
        uint64_t magic = header_magic(m);
        if (magic == kInlineMagic) {
            return op == AcqOp::Try ? inline_try(m) : inline_acquire(m);
        }
        if (magic == kDirectMagic) {
            DirectHeader* h = reinterpret_cast<DirectHeader*>(m);
            return op == AcqOp::Try ? direct_try(h) : direct_acquire(h);
        }
        if (magic == kClaimMagic) sm = reinterpret_cast<ClaimedHeader*>(m)->shim;
    }
    if (sm == nullptr && t_state.guard == 0 && shim_active() &&
        !tl_ignored(m)) {
        if (g_ignore_set.find(m) != nullptr || !filter_claimable(m, caller)) {
            tl_ignore_add(m);
        } else {
            sm = try_claim(m);
            if (sm == nullptr) tl_ignore_add(m);
        }
    }
    if (sm != nullptr) {
        if (op == AcqOp::Try) return shim_trylock(sm);
        // Timed degrades to a blocking lock (documented caveat).
        return shim_lock_acquire(sm);
    }
    count_passthrough();
    switch (op) {
        case AcqOp::Try:   return CALL_REAL(pthread_mutex_trylock, m);
#ifndef __APPLE__
        case AcqOp::Timed: return CALL_REAL(pthread_mutex_timedlock, m, ts);
#endif
        default:           (void)ts; return CALL_REAL(pthread_mutex_lock, m);
    }
}

int hook_mutex_unlock(pthread_mutex_t* m) {
    if (((uintptr_t)m & 7) == 0) {
        uint64_t magic = header_magic(m);
        if (magic == kInlineMagic) return inline_release(m);
        if (magic == kDirectMagic) return direct_release(reinterpret_cast<DirectHeader*>(m));
        if (magic == kClaimMagic) return shim_unlock(reinterpret_cast<ClaimedHeader*>(m)->shim);
    }
    return CALL_REAL(pthread_mutex_unlock, m);
}

int hook_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a) {
    if (g_cfg.ready.load(std::memory_order_acquire) && t_state.guard == 0) {
        // Re-init over a live claim.
        uint64_t magic = ((uintptr_t)m & 7) == 0 ? header_magic(m) : 0;
        if (is_site_claim(magic)) {
            release_site_claim(m, magic);
        } else if (ShimMutex* old = lookup(m)) {
            release_claim(m, old);
        }
        if (g_cfg.enabled) {
            bool ignore = false;
            bool nonplain = false;
            if (a != nullptr) {
                int v = 0;
                nonplain = pthread_mutexattr_gettype(a, &v) == 0 &&
                           (v == PTHREAD_MUTEX_RECURSIVE || v == PTHREAD_MUTEX_ERRORCHECK);
                if (pthread_mutexattr_getpshared(a, &v) == 0 &&
                    v == PTHREAD_PROCESS_SHARED) {
                    ignore = true;
                }
#ifdef __linux__
                if (!ignore && pthread_mutexattr_getprotocol(a, &v) == 0 &&
                    v != PTHREAD_PRIO_NONE) {
                    ignore = true;
                }
                if (!ignore && pthread_mutexattr_getrobust(a, &v) == 0 &&
                    v == PTHREAD_MUTEX_ROBUST) {
                    ignore = true;
                }
#endif
            }
            // A registration that follows this init must use the wrapper.
            if (nonplain) {
                t_state.nonplain_init = m;
            } else if (t_state.nonplain_init == m) {
                t_state.nonplain_init = nullptr;
            }
            if (ignore) {
                if (!g_ignore_set.insert(m, (void*)1)) {
                    disable_claims("ignore table full");
                }
                g_ignored.fetch_add(1, std::memory_order_relaxed);
                if (g_cfg.log) shim_msg("mutex_shim: ignoring mutex %p "
                                        "(pshared/robust/priority attr)\n", (void*)m);
            } else {
                g_ignore_set.erase(m); // address reuse: allow claiming again
            }
        }
    }
    return CALL_REAL(pthread_mutex_init, m, a);
}

int hook_mutex_destroy(pthread_mutex_t* m) {
    uint64_t magic = ((uintptr_t)m & 7) == 0 ? header_magic(m) : 0;
    if (is_site_claim(magic)) {
        release_site_claim(m, magic);
        return 0; // as below
    }
    ShimMutex* sm = lookup(m);
    if (sm != nullptr) {
        release_claim(m, sm);
        return 0; // the real mutex was left unlocked and holds no resources
    }
    if (g_cfg.ready.load(std::memory_order_acquire) && g_cfg.enabled &&
        t_state.guard == 0) {
        g_ignore_set.erase(m);
    }
    return CALL_REAL(pthread_mutex_destroy, m);
}

int hook_cond_wait_common(pthread_cond_t* c, pthread_mutex_t* m,
                          const struct timespec* abstime) {
    if (((uintptr_t)m & 7) == 0 && is_site_claim(header_magic(m))) {
        // Its glibc bytes are gone and the paths keep no shadow mutex; a
        // silent fallback would wait on garbage.
        shim_fatal("pthread_cond_wait on a mutex registered through site path "
                   "direct, inline or colocated; a registered site must be a "
                   "plain mutex (run it with MUTEX_SHIM_SITE_PATH=wrapper)");
    }
    ShimMutex* sm = lookup(m);
    if (sm == nullptr) {
        return abstime != nullptr ? CALL_REAL(pthread_cond_timedwait, c, m, abstime)
                                  : CALL_REAL(pthread_cond_wait, c, m);
    }
    uint32_t me = t_state.tid_plus1;
    if (me == 0 || sm->owner_plus1.load(std::memory_order_relaxed) != me) {
        return EPERM;
    }
    if (g_cfg.cond_strict && g_cond_map.find(c) != (void*)sm) {
        g_cond_map.insert(c, (void*)sm); // best effort; full table = LiTL mode
    }
    uint32_t saved_depth = sm->depth;
    t_state.guard++;
    // Shadow-mutex protocol: hold the shadow across "release custom lock" so
    // a strict signaler (which also takes the shadow) cannot fire the condvar
    // before this thread is atomically parked on it.
    CALL_REAL(pthread_mutex_lock, &sm->shadow);
    sm->owner_plus1.store(0, std::memory_order_relaxed);
    sm->depth = 0;
    release_side_fence();
    sm->impl->unlock(me - 1);
    int rc = abstime != nullptr
                 ? CALL_REAL(pthread_cond_timedwait, c, &sm->shadow, abstime)
                 : CALL_REAL(pthread_cond_wait, c, &sm->shadow);
    CALL_REAL(pthread_mutex_unlock, &sm->shadow);
    sm->impl->lock(me - 1);
    t_state.guard--;
    acquire_side_fence();
    sm->owner_plus1.store(me, std::memory_order_release); // see shim_lock_acquire
    sm->depth = saved_depth;
    sm->acquisitions++;
    count_acquisition(sm, me, false);
    g_slots[me - 1].cond_waits++;
    return rc;
}

int hook_cond_wake(pthread_cond_t* c, bool broadcast) {
    ShimMutex* sm = nullptr;
    if (g_cfg.ready.load(std::memory_order_acquire) && g_cfg.enabled &&
        g_cfg.cond_strict) {
        sm = (ShimMutex*)g_cond_map.find(c);
    }
    if (sm != nullptr) {
        t_state.guard++;
        CALL_REAL(pthread_mutex_lock, &sm->shadow);
        int rc = broadcast ? CALL_REAL(pthread_cond_broadcast, c)
                           : CALL_REAL(pthread_cond_signal, c);
        CALL_REAL(pthread_mutex_unlock, &sm->shadow);
        t_state.guard--;
        return rc;
    }
    return broadcast ? CALL_REAL(pthread_cond_broadcast, c)
                     : CALL_REAL(pthread_cond_signal, c);
}

int hook_cond_destroy(pthread_cond_t* c) {
    if (g_cfg.ready.load(std::memory_order_acquire) && g_cfg.enabled) {
        g_cond_map.erase(c);
    }
    return CALL_REAL(pthread_cond_destroy, c);
}

bool region_flags_match(int flags) {
    switch (g_cfg.region_flags) {
        case 0:  return (flags & MAP_SHARED) != 0;
#ifdef MAP_ANONYMOUS
        case 1:  return (flags & (MAP_SHARED | MAP_ANONYMOUS)) != 0;
#else
        case 1:  return (flags & (MAP_SHARED | MAP_ANON)) != 0;
#endif
        default: return true;
    }
}

void* hook_mmap(void* a, size_t len, int prot, int flags, int fd, off_t off) {
    void* r = CALL_REAL(mmap, a, len, prot, flags, fd, off);
    if (r != MAP_FAILED && g_cfg.ready.load(std::memory_order_acquire) &&
        g_cfg.enabled && g_cfg.scope == Scope::Region && region_flags_match(flags)) {
        add_region(r, len);
    }
    return r;
}

int hook_munmap(void* a, size_t len) {
    if (g_cfg.ready.load(std::memory_order_acquire) && g_cfg.enabled &&
        g_cfg.scope == Scope::Region) {
        remove_region(a, len);
    }
    return CALL_REAL(munmap, a, len);
}

// ───────────────────────── init / stats teardown ────────────────────────────

uint32_t env_u32(const char* name, uint32_t dflt, uint32_t lo, uint32_t hi) {
    const char* s = getenv(name);
    if (s == nullptr || *s == 0) return dflt;
    unsigned long v = strtoul(s, nullptr, 10);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return (uint32_t)v;
}

bool env_flag(const char* name, bool dflt) {
    const char* s = getenv(name);
    if (s == nullptr || *s == 0) return dflt;
    return !(s[0] == '0' && s[1] == 0);
}

__attribute__((constructor))
void shim_init() {
    if (g_cfg.ready.load(std::memory_order_acquire)) return;
#ifndef __APPLE__
    ensure_reals();
#endif
    const char* ln = getenv("MUTEX_SHIM_LOCK");
    g_cfg.enabled = ln != nullptr && *ln != 0;
    if (g_cfg.enabled) {
        strncpy(g_cfg.lock_name, ln, sizeof g_cfg.lock_name - 1);
    }
    g_cfg.max_threads = env_u32("MUTEX_SHIM_MAX_THREADS", 128, 2, 65536);
    g_cfg.stats = env_flag("MUTEX_SHIM_STATS", false);
    g_cfg.log = env_flag("MUTEX_SHIM_LOG", false);
    g_cfg.cond_strict = env_flag("MUTEX_SHIM_COND_STRICT", true);
    g_cfg.strict = env_flag("MUTEX_SHIM_STRICT", false);
    g_cfg.fence = env_flag("MUTEX_SHIM_FENCE", true);
    const char* sf = getenv("MUTEX_SHIM_STATS_FILE");
    if (sf != nullptr) {
        if (strlen(sf) >= sizeof g_cfg.stats_file) {
            shim_msg("mutex_shim: WARNING: MUTEX_SHIM_STATS_FILE is longer than %zu "
                     "bytes; stats go to stderr.\n", sizeof g_cfg.stats_file - 1);
        } else {
            strncpy(g_cfg.stats_file, sf, sizeof g_cfg.stats_file - 1);
        }
    }
    const char* tl = getenv("MUTEX_SHIM_TARGET_LIBS");
    if (tl != nullptr) strncpy(g_cfg.target_libs, tl, sizeof g_cfg.target_libs - 1);

    const char* sc = getenv("MUTEX_SHIM_SCOPE");
    if (sc != nullptr) {
        if (strcmp(sc, "app") == 0) g_cfg.scope = Scope::App;
        else if (strcmp(sc, "region") == 0) g_cfg.scope = Scope::Region;
        else if (strcmp(sc, "registered") == 0) g_cfg.scope = Scope::Registered;
        else g_cfg.scope = Scope::All;
    }
    const char* rf = getenv("MUTEX_SHIM_REGION_FLAGS");
    if (rf != nullptr) {
        if (strcmp(rf, "anon") == 0) g_cfg.region_flags = 1;
        else if (strcmp(rf, "all") == 0) g_cfg.region_flags = 2;
    }

    // The site path, resolved for this lock. A wrong value stops the
    // program: a typo must not silently run another experiment.
    const char* sp = getenv("MUTEX_SHIM_SITE_PATH");
    SitePath path = SitePath::Auto;
    if (sp != nullptr && *sp != 0) {
        if (strcmp(sp, "inline") == 0) path = SitePath::Inline;
        else if (strcmp(sp, "direct") == 0) path = SitePath::Direct;
        else if (strcmp(sp, "wrapper") == 0) path = SitePath::Wrapper;
        else if (strcmp(sp, "colocated") == 0) path = SitePath::Colocated;
        else if (strcmp(sp, "auto") == 0) path = SitePath::Auto;
        else {
            shim_fatal("MUTEX_SHIM_SITE_PATH must be auto, inline, direct, colocated or wrapper");
        }
    }
    if (g_cfg.enabled) {
        InlineKind kind = inline_kind_for(g_cfg.lock_name);
        if (path == SitePath::Inline && kind == InlineKind::None) {
            shim_msg("mutex_shim: %s cannot live inside a pthread_mutex_t (%zu bytes "
                     "after the header; inline locks: spin, hard_spin, exp_spin)\n",
                     g_cfg.lock_name, kInlineBytes);
            shim_fatal("MUTEX_SHIM_SITE_PATH=inline for a lock that does not fit");
        }
        if (path == SitePath::Auto) {
            path = kind != InlineKind::None ? SitePath::Inline : SitePath::Colocated;
        }
        if (path == SitePath::Inline) g_inline_kind = kind;
    }
    g_cfg.site_path = path;

    g_free_tids = (uint32_t*)calloc(g_cfg.max_threads, sizeof(uint32_t));
    void* slots = nullptr;
    if (posix_memalign(&slots, 64, (size_t)g_cfg.max_threads * sizeof(ThreadSlot)) == 0) {
        memset(slots, 0, (size_t)g_cfg.max_threads * sizeof(ThreadSlot));
        g_slots = (ThreadSlot*)slots;
    }
    g_ignore_set.init(16384);
    g_cond_map.init(8192);
    pthread_key_create(&g_tid_key, tid_key_dtor);

    if (g_cfg.scope == Scope::App) {
        init_app_ranges();
        if (g_app_nranges == 0) {
            shim_msg("mutex_shim: WARNING: scope=app but no executable text "
                     "ranges found; nothing will be claimed.\n");
        }
    }

    bool ok = g_free_tids != nullptr && g_slots != nullptr &&
              g_ignore_set.e != nullptr && g_cond_map.e != nullptr;
    g_cfg.claims_allowed.store(g_cfg.enabled && ok, std::memory_order_release);
    g_cfg.ready.store(true, std::memory_order_release);

    if (g_cfg.log) {
        shim_msg("mutex_shim: ready (lock=%s scope=%s site_path=%s max_threads=%u fence=%d)\n",
                 g_cfg.enabled ? g_cfg.lock_name : "<none: passthrough>",
                 scope_name(g_cfg.scope), site_path_name(g_cfg.site_path),
                 g_cfg.max_threads, g_cfg.fence ? 1 : 0);
    }
}

__attribute__((destructor))
void shim_fini() {
    // Shutdown mode: exit() runs static destructors, and libc teardown paths
    // (e.g. fflush -> flockfile on macOS) can present never-before-seen
    // mutexes to the hooks. Claiming one now would call get_mutex() on an
    // already-destroyed factory table, so stop claiming; existing claims keep
    // working. This TU is linked after bench_utils.cpp, so this finalizer
    // runs before bench_utils' static destructors.
    g_cfg.claims_allowed.store(false, std::memory_order_release);
    if (!g_cfg.ready.load(std::memory_order_acquire) || !g_cfg.stats) return;

    uint64_t acq = 0, cwaits = 0, tbusy = 0;
    uint64_t passthrough = g_passthrough.load(std::memory_order_relaxed);
    uint64_t path_claimed[kSitePaths] = {0};
    uint64_t site_claims[kMaxSites] = {0};
    uint64_t site_acq[kMaxSites] = {0}, site_held[kMaxSites] = {0}, site_busy[kMaxSites] = {0};
    for (int p = 0; p < kSitePaths; p++) {
        path_claimed[p] = g_path_claimed[p].load(std::memory_order_relaxed);
    }
    for (int k = 0; k < kMaxSites; k++) {
        site_claims[k] = g_site_claimed[k].load(std::memory_order_relaxed);
    }
    uint32_t created = g_tids_created.load(std::memory_order_relaxed);
    if (created > g_cfg.max_threads) created = g_cfg.max_threads;
    if (g_slots != nullptr) {
        for (uint32_t i = 0; i < created; i++) {
            acq += g_slots[i].acquisitions;
            cwaits += g_slots[i].cond_waits;
            tbusy += g_slots[i].trylock_busy;
            passthrough += g_slots[i].passthrough;
            for (int p = 0; p < kSitePaths; p++) {
                path_claimed[p] += g_slots[i].path_claimed[p];
            }
            for (int k = 0; k < kMaxSites; k++) {
                site_claims[k] += g_slots[i].site_claimed[k];
                site_acq[k] += g_slots[i].site_acquisitions[k];
                site_held[k] += g_slots[i].site_found_held[k];
                site_busy[k] += g_slots[i].site_trylock_busy[k];
            }
        }
    }
    uint64_t claimed = 0, registered = 0;
    for (int k = 0; k < kMaxSites; k++) claimed += site_claims[k];
    for (int p = 0; p < kSitePaths; p++) registered += path_claimed[p];
    // Peak resident memory of the whole process: what the claimed locks
    // cost the target (ru_maxrss is in KiB on Linux, bytes on macOS).
    long max_rss_kb = 0;
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
#ifdef __APPLE__
        max_rss_kb = usage.ru_maxrss / 1024;
#else
        max_rss_kb = usage.ru_maxrss;
#endif
    }
    int fd = 2;
    bool close_fd = false;
    if (g_cfg.stats_file[0] != 0) {
        int f = open(g_cfg.stats_file, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (f >= 0) { fd = f; close_fd = true; }
    }
    char buf[4096];
    // shim_acquisitions and the sites' acquisitions, found_held and
    // trylock_busy count the wrapper only: direct and inline count nothing.
    int n = snprintf(buf, sizeof buf,
                     "lock_name=%s\n"
                     "scope=%s\n"
                     "site_path=%s\n"
                     "fence=%d\n"
                     "max_threads=%u\n"
                     "claimed_mutexes=%llu\n"
                     "claimed_at_register=%llu\n"
                     "claimed_on_first_use=%llu\n"
                     "registered_inline=%llu\n"
                     "registered_direct=%llu\n"
                     "registered_wrapper=%llu\n"
                     "registered_colocated=%llu\n"
                     "colocated_bytes=%llu\n"
                     "colocated_spills=%llu\n"
                     "ignored_mutexes=%llu\n"
                     "shim_acquisitions=%llu\n"
                     "cond_waits=%llu\n"
                     "trylock_busy=%llu\n"
                     "passthrough_locks=%llu\n"
                     "eperm_unlocks=%llu\n"
                     "thread_ids_created=%llu\n"
                     "peak_live_threads=%u\n"
                     "unknown_sites=%llu\n"
                     "max_rss_kb=%ld\n",
                     g_cfg.enabled ? g_cfg.lock_name : "<none>",
                     scope_name(g_cfg.scope),
                     site_path_name(g_cfg.site_path),
                     g_cfg.fence ? 1 : 0,
                     g_cfg.max_threads,
                     (unsigned long long)claimed,
                     (unsigned long long)registered,
                     (unsigned long long)(claimed - registered),
                     (unsigned long long)path_claimed[(int)SitePath::Inline],
                     (unsigned long long)path_claimed[(int)SitePath::Direct],
                     (unsigned long long)path_claimed[(int)SitePath::Wrapper],
                     (unsigned long long)path_claimed[(int)SitePath::Colocated],
                     (unsigned long long)(g_colocated_measured.load(std::memory_order_acquire)
                                              ? g_colocated_bytes.load(std::memory_order_relaxed)
                                              : 0),
                     (unsigned long long)g_colocated_spills.load(std::memory_order_relaxed),
                     (unsigned long long)g_ignored.load(std::memory_order_relaxed),
                     (unsigned long long)acq,
                     (unsigned long long)cwaits,
                     (unsigned long long)tbusy,
                     (unsigned long long)passthrough,
                     (unsigned long long)g_eperm_unlocks.load(std::memory_order_relaxed),
                     (unsigned long long)g_tids_created.load(std::memory_order_relaxed),
                     g_peak_live_tids,
                     (unsigned long long)g_unknown_sites.load(std::memory_order_relaxed),
                     max_rss_kb);
    // One block per site that claimed anything: site.<name>.<counter>=N.
    int nsites = g_nsites.load(std::memory_order_acquire);
    for (int k = 0; k < nsites && n > 0 && (size_t)n < sizeof buf; k++) {
        if (site_claims[k] == 0 && site_acq[k] == 0) continue;
        const char* name = g_site_names[k];
        n += snprintf(buf + n, sizeof buf - (size_t)n,
                      "site.%s.claimed=%llu\n"
                      "site.%s.acquisitions=%llu\n"
                      "site.%s.found_held=%llu\n"
                      "site.%s.trylock_busy=%llu\n",
                      name, (unsigned long long)site_claims[k],
                      name, (unsigned long long)site_acq[k],
                      name, (unsigned long long)site_held[k],
                      name, (unsigned long long)site_busy[k]);
    }
    if (n > (int)sizeof buf) n = (int)sizeof buf;
    if (n > 0) {
        ssize_t r = write(fd, buf, (size_t)n);
        (void)r;
    }
    if (close_fd) close(fd);
}

} // namespace

// ───────────────────────────── exported hooks ───────────────────────────────

// Site registration (see the header comment). Targets look it up with
// dlsym(RTLD_DEFAULT, "mutex_shim_register"). Returns 1 if the mutex was
// claimed, 0 if it stays a real pthread mutex (shim inert, or claims off).
extern "C" __attribute__((visibility("default")))
int mutex_shim_register(pthread_mutex_t* m, const char* site) {
    return register_mutex(m, site, nullptr, 0);
}

// Site path colocated (header comment): the bytes of storage, 8-byte aligned,
// the target should allocate next to each mutex of `site` and pass to
// mutex_shim_register_at() for the shim to build that mutex's lock in; 0
// when the shim builds its locks itself (any other path, or inert), and then
// the target should allocate nothing extra. The same for every call of a run.
extern "C" __attribute__((visibility("default")))
size_t mutex_shim_site_storage(const char* site) {
    (void)site; // every site gets the same lock
    if (!g_cfg.ready.load(std::memory_order_acquire) || !g_cfg.enabled ||
        g_cfg.site_path != SitePath::Colocated) {
        return 0;
    }
    return colocated_bytes();
}

// mutex_shim_register() with the storage mutex_shim_site_storage() asked for.
// The storage belongs to the target and must outlive the mutex; the shim
// never frees it. Without enough storage the mutex is claimed as direct.
extern "C" __attribute__((visibility("default")))
int mutex_shim_register_at(pthread_mutex_t* m, const char* site, void* storage, size_t bytes) {
    return register_mutex(m, site, storage, bytes);
}

#ifdef __APPLE__

// dyld interposing: tuples in __DATA,__interpose rebind every image except
// this one. Requires DYLD_INSERT_LIBRARIES and a non-hardened target.
#define SHIM_INTERPOSE(name)                                                   \
    __attribute__((used, section("__DATA,__interpose")))                       \
    static const void* const interpose_##name[2] = {                           \
        reinterpret_cast<const void*>(&my_##name),                             \
        reinterpret_cast<const void*>(&::name)};

static int my_pthread_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a) {
    return hook_mutex_init(m, a);
}
static int my_pthread_mutex_destroy(pthread_mutex_t* m) { return hook_mutex_destroy(m); }
static int my_pthread_mutex_lock(pthread_mutex_t* m) {
    return hook_mutex_acquire(m, __builtin_return_address(0), AcqOp::Lock, nullptr);
}
static int my_pthread_mutex_trylock(pthread_mutex_t* m) {
    return hook_mutex_acquire(m, __builtin_return_address(0), AcqOp::Try, nullptr);
}
static int my_pthread_mutex_unlock(pthread_mutex_t* m) { return hook_mutex_unlock(m); }
static int my_pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) {
    return hook_cond_wait_common(c, m, nullptr);
}
static int my_pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m,
                                     const struct timespec* ts) {
    return hook_cond_wait_common(c, m, ts);
}
static int my_pthread_cond_signal(pthread_cond_t* c) { return hook_cond_wake(c, false); }
static int my_pthread_cond_broadcast(pthread_cond_t* c) { return hook_cond_wake(c, true); }
static int my_pthread_cond_destroy(pthread_cond_t* c) { return hook_cond_destroy(c); }
static void* my_mmap(void* a, size_t l, int p, int f, int fd, off_t o) {
    return hook_mmap(a, l, p, f, fd, o);
}
static int my_munmap(void* a, size_t l) { return hook_munmap(a, l); }

SHIM_INTERPOSE(pthread_mutex_init)
SHIM_INTERPOSE(pthread_mutex_destroy)
SHIM_INTERPOSE(pthread_mutex_lock)
SHIM_INTERPOSE(pthread_mutex_trylock)
SHIM_INTERPOSE(pthread_mutex_unlock)
SHIM_INTERPOSE(pthread_cond_wait)
SHIM_INTERPOSE(pthread_cond_timedwait)
SHIM_INTERPOSE(pthread_cond_signal)
SHIM_INTERPOSE(pthread_cond_broadcast)
SHIM_INTERPOSE(pthread_cond_destroy)
SHIM_INTERPOSE(mmap)
SHIM_INTERPOSE(munmap)

#else // ── Linux: export the POSIX names; LD_PRELOAD puts us first in scope ──

// glibc declares most of these noexcept in C++ (__THROW/__THROWNL); the
// definitions must match or the compiler rejects the redeclaration.
#if defined(__GLIBC__)
#define SHIM_NOTHROW noexcept
#else
#define SHIM_NOTHROW
#endif

extern "C" {

int pthread_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a) SHIM_NOTHROW {
    return hook_mutex_init(m, a);
}
int pthread_mutex_destroy(pthread_mutex_t* m) SHIM_NOTHROW {
    return hook_mutex_destroy(m);
}
int pthread_mutex_lock(pthread_mutex_t* m) SHIM_NOTHROW {
    return hook_mutex_acquire(m, __builtin_return_address(0), AcqOp::Lock, nullptr);
}
int pthread_mutex_trylock(pthread_mutex_t* m) SHIM_NOTHROW {
    return hook_mutex_acquire(m, __builtin_return_address(0), AcqOp::Try, nullptr);
}
int pthread_mutex_timedlock(pthread_mutex_t* m, const struct timespec* ts) SHIM_NOTHROW {
    return hook_mutex_acquire(m, __builtin_return_address(0), AcqOp::Timed, ts);
}
int pthread_mutex_unlock(pthread_mutex_t* m) SHIM_NOTHROW {
    return hook_mutex_unlock(m);
}
int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) {
    return hook_cond_wait_common(c, m, nullptr);
}
int pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m,
                           const struct timespec* ts) {
    return hook_cond_wait_common(c, m, ts);
}
int pthread_cond_signal(pthread_cond_t* c) SHIM_NOTHROW {
    return hook_cond_wake(c, false);
}
int pthread_cond_broadcast(pthread_cond_t* c) SHIM_NOTHROW {
    return hook_cond_wake(c, true);
}
int pthread_cond_destroy(pthread_cond_t* c) SHIM_NOTHROW {
    return hook_cond_destroy(c);
}
void* mmap(void* a, size_t l, int p, int f, int fd, off_t o) SHIM_NOTHROW {
    return hook_mmap(a, l, p, f, fd, o);
}
#if defined(__GLIBC__) && !defined(_FILE_OFFSET_BITS)
// Apps built with _FILE_OFFSET_BITS=64 bind to the distinct mmap64 symbol;
// without this hook their shared-memory regions would escape region scope.
void* mmap64(void* a, size_t l, int p, int f, int fd, off64_t o) SHIM_NOTHROW {
    return hook_mmap(a, l, p, f, fd, (off_t)o);
}
#endif
int munmap(void* a, size_t l) SHIM_NOTHROW {
    return hook_munmap(a, l);
}

#ifdef SHIM_HAVE_NUMAIF
// numa_alloc_onnode() & friends mmap anonymous memory and then mbind it;
// in region scope an mbind()-ed range is exactly the "interesting" memory.
long mbind(void* start, unsigned long len, int mode, const unsigned long* nmask,
           unsigned long maxnode, unsigned flags) {
    typedef long (*fn_mbind)(void*, unsigned long, int, const unsigned long*,
                             unsigned long, unsigned);
    static std::atomic<fn_mbind> real_mbind{nullptr};
    fn_mbind fn = real_mbind.load(std::memory_order_acquire);
    if (fn == nullptr) {
        fn = (fn_mbind)dlsym(RTLD_NEXT, "mbind");
        if (fn == nullptr) { errno = ENOSYS; return -1; }
        real_mbind.store(fn, std::memory_order_release);
    }
    long rc = fn(start, len, mode, nmask, maxnode, flags);
    if (rc == 0 && g_cfg.ready.load(std::memory_order_acquire) && g_cfg.enabled &&
        g_cfg.scope == Scope::Region) {
        add_region(start, len);
    }
    return rc;
}
#endif // SHIM_HAVE_NUMAIF

} // extern "C"

#endif // __APPLE__
