// Inventory probe: for every name get_mutex() accepts, prints the C++ class
// behind it, where its lock() and unlock() live in the library, and how much
// heap it uses at several thread counts. `python -m scripts inventory` reads
// this CSV and adds what the disassembly of lock() and unlock() shows.
//
// Each lock runs in its own child process, so a lock that crashes or hangs
// on the single-threaded path is reported instead of stopping the probe.
//
// Memory is the bytes the code asks the heap for (malloc and operator new,
// minus what it frees), counted by a hook on every allocation: on macOS the
// allocator's logging hook, on Linux (glibc) wrappers around malloc and free.
// The allocator's own statistics are not used: macOS counts a cached freed
// block as still in use, so a new object that reuses it looks free.

#include "bench_utils.hpp"
#include "cxl_utils.hpp"

#include <cxxabi.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <typeinfo>
#include <vector>

#include <cerrno>
#include <cstring>

namespace {

constexpr size_t kThreadCounts[] = {1, 2, 4, 8, 16, 32, 64};
constexpr int kSteadyCycles = 1000;
constexpr unsigned kTimeoutSeconds = 10;

// SoftwareMutex's virtual functions in declaration order (Itanium C++ ABI):
// the virtual destructor takes slots 0 and 1, then init, lock, unlock.
constexpr int kLockSlot = 3;
constexpr int kUnlockSlot = 4;

// Live heap bytes and allocation count since tracking began. A small
// open-addressing table maps each tracked pointer to its size; it cannot
// allocate, since it runs inside the allocator hooks.
struct HeapTracker {
    static constexpr size_t kSlots = 1 << 18;
    static constexpr uintptr_t kDeleted = 1;
    struct Slot { uintptr_t ptr; size_t size; };

    Slot slots[kSlots];
    bool enabled = false;
    long long live_bytes = 0;
    long long allocations = 0;

    static size_t hash(uintptr_t p) { return (p >> 4) * 0x9E3779B97F4A7C15ull >> 46; }

    void start() {
        std::memset(slots, 0, sizeof(slots));
        live_bytes = 0;
        allocations = 0;
        enabled = true;
    }

    void allocated(void* p, size_t size) {
        if (!enabled || p == nullptr) return;
        allocations++;
        live_bytes += static_cast<long long>(size);
        for (size_t i = hash(reinterpret_cast<uintptr_t>(p)), n = 0; n < kSlots; i = (i + 1) % kSlots, n++) {
            if (slots[i].ptr == 0 || slots[i].ptr == kDeleted) {
                slots[i] = {reinterpret_cast<uintptr_t>(p), size};
                return;
            }
        }
    }

    void freed(void* p) {
        if (!enabled || p == nullptr) return;
        for (size_t i = hash(reinterpret_cast<uintptr_t>(p)), n = 0; n < kSlots && slots[i].ptr != 0;
             i = (i + 1) % kSlots, n++) {
            if (slots[i].ptr == reinterpret_cast<uintptr_t>(p)) {
                live_bytes -= static_cast<long long>(slots[i].size);
                slots[i].ptr = kDeleted;
                return;
            }
        }
    }
};

HeapTracker heap;

}  // namespace

#if defined(__APPLE__)
// The allocator's logging hook (libmalloc), used by malloc stack logging.
typedef void(malloc_logger_t)(uint32_t type, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3,
                              uintptr_t result, uint32_t num_hot_frames_to_skip);
extern "C" malloc_logger_t* malloc_logger;

namespace {
constexpr uint32_t kLogAllocate = 2;
constexpr uint32_t kLogDeallocate = 4;

void log_allocation(uint32_t type, uintptr_t, uintptr_t arg2, uintptr_t arg3, uintptr_t result, uint32_t) {
    if ((type & kLogAllocate) && (type & kLogDeallocate)) {  // realloc: arg2 old pointer, arg3 new size
        heap.freed(reinterpret_cast<void*>(arg2));
        heap.allocated(reinterpret_cast<void*>(result), arg3);
    } else if (type & kLogAllocate) {
        heap.allocated(reinterpret_cast<void*>(result), arg2);
    } else if (type & kLogDeallocate) {
        heap.freed(reinterpret_cast<void*>(arg2));
    }
}

void install_heap_hooks() { malloc_logger = log_allocation; }
}  // namespace
#elif defined(__GLIBC__)
// Wrappers that interpose on glibc's allocator for the whole process,
// including operator new and the lock library.
extern "C" {
void* __libc_malloc(size_t);
void* __libc_calloc(size_t, size_t);
void* __libc_realloc(void*, size_t);
void* __libc_memalign(size_t, size_t);
void __libc_free(void*);

void* malloc(size_t size) {
    void* p = __libc_malloc(size);
    heap.allocated(p, size);
    return p;
}
void* calloc(size_t count, size_t size) {
    void* p = __libc_calloc(count, size);
    heap.allocated(p, count * size);
    return p;
}
void* realloc(void* old, size_t size) {
    heap.freed(old);
    void* p = __libc_realloc(old, size);
    heap.allocated(p, size);
    return p;
}
void* memalign(size_t alignment, size_t size) {
    void* p = __libc_memalign(alignment, size);
    heap.allocated(p, size);
    return p;
}
void* aligned_alloc(size_t alignment, size_t size) { return memalign(alignment, size); }
int posix_memalign(void** out, size_t alignment, size_t size) {
    void* p = memalign(alignment, size);
    if (p == nullptr) return ENOMEM;
    *out = p;
    return 0;
}
void free(void* p) {
    heap.freed(p);
    __libc_free(p);
}
}

namespace {
void install_heap_hooks() {}
}  // namespace
#else
#error "lock_inventory counts heap use on macOS and glibc only"
#endif

namespace {

std::string demangle(const char* name) {
    int status = 0;
    char* readable = abi::__cxa_demangle(name, nullptr, nullptr, &status);
    std::string result = status == 0 && readable ? readable : name;
    std::free(readable);
    return result;
}

// Offset of the function in its image (the address a disassembly of the
// library shows) and the nearest exported symbol, for a cross-check.
struct Location {
    uintptr_t offset = 0;
    std::string symbol;
};

Location locate(void* function) {
    Location where;
    Dl_info info;
    if (dladdr(function, &info) != 0) {
        where.offset = reinterpret_cast<uintptr_t>(function) - reinterpret_cast<uintptr_t>(info.dli_fbase);
        if (info.dli_sname != nullptr) where.symbol = info.dli_sname;
    }
    return where;
}

Location virtual_function(SoftwareMutex* lock, int slot) {
    void** vtable = *reinterpret_cast<void***>(lock);
    return locate(vtable[slot]);
}

std::string csv_field(const std::string& text) {
    std::string quoted = "\"";
    for (char c : text) quoted += c == '"' ? std::string("\"\"") : std::string(1, c);
    return quoted + "\"";
}

const char* arch() {
#if defined(__x86_64__)
    return "x86_64";
#elif defined(__aarch64__)
    return "arm64";
#else
    return "unknown";
#endif
}

void probe(const std::string& name) {
    // ALLOCATE consults the preload shim's thread-local arena (lock_storage.hpp).
    // macOS allocates a thread's thread_locals on first touch: do it before
    // counting, or the first thread count's memory includes it.
    FREE(ALLOCATE(1), 1);
    for (size_t threads : kThreadCounts) {
        heap.start();
        SoftwareMutex* lock = get_mutex(name.c_str(), threads);
        long long constructed = heap.live_bytes;
        lock->init(threads);
        long long initialised = heap.live_bytes;
        lock->lock(0);
        lock->unlock(0);
        long long first_use = heap.live_bytes;
        long long allocations_before = heap.allocations;
        for (int i = 0; i < kSteadyCycles; i++) {
            lock->lock(0);
            lock->unlock(0);
        }
        long long steady = heap.live_bytes - first_use;
        double allocations_per_cycle =
            static_cast<double>(heap.allocations - allocations_before) / kSteadyCycles;
        heap.enabled = false;
        Location lock_fn = virtual_function(lock, kLockSlot);
        Location unlock_fn = virtual_function(lock, kUnlockSlot);
        // Not destroyed: some locks' destroy() is unsafe to call, and the
        // child exits after its last thread count anyway.
        std::printf("%s,ok,%s,%s,%zu,%lld,%lld,%lld,%lld,%g,0x%llx,0x%llx,%s,%s\n",
            name.c_str(), csv_field(demangle(typeid(*lock).name())).c_str(),
            csv_field(lock->name()).c_str(), threads,
            constructed, initialised - constructed, first_use - initialised, steady,
            allocations_per_cycle,
            static_cast<unsigned long long>(lock_fn.offset),
            static_cast<unsigned long long>(unlock_fn.offset),
            csv_field(demangle(lock_fn.symbol.c_str())).c_str(),
            csv_field(demangle(unlock_fn.symbol.c_str())).c_str());
        std::fflush(stdout);
    }
}

}  // namespace

int main() {
    install_heap_hooks();
#if defined(__VERSION__)
    std::printf("# lock_inventory arch=%s compiler=%s\n", arch(), csv_field(__VERSION__).c_str());
#else
    std::printf("# lock_inventory arch=%s\n", arch());
#endif
    std::printf("name,status,class,reported_name,threads,object_bytes,init_bytes,first_use_bytes,"
                "steady_bytes,allocations_per_cycle,lock_offset,unlock_offset,lock_symbol,unlock_symbol\n");
    std::fflush(stdout);
    int failures = 0;
    for (const std::string& name : mutex_names()) {
        pid_t child = fork();
        if (child == 0) {
            alarm(kTimeoutSeconds);
            try {
                probe(name);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "%s: %s\n", name.c_str(), error.what());
                _exit(1);
            }
            _exit(0);
        }
        int status = 0;
        waitpid(child, &status, 0);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) continue;
        failures++;
        std::string reason = WIFSIGNALED(status)
            ? (WTERMSIG(status) == SIGALRM ? "hang" : std::string("signal ") + strsignal(WTERMSIG(status)))
            : "exit " + std::to_string(WEXITSTATUS(status));
        std::printf("%s,%s,,,,,,,,,,,,\n", name.c_str(), csv_field(reason).c_str());
        std::fflush(stdout);
    }
    return failures == 0 ? 0 : 1;
}
