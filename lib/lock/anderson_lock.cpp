#include "lock.hpp"
#include "../utils/cxl_utils.hpp"
#include "../utils/region_layout.hpp"
#include <atomic>
#include <new>

// Anderson's array-based queue lock (T. Anderson, IEEE TPDS 1990). Registered
// as "ring_ticket" until 2026-12-02, when it was renamed after its origin.
//
//   lock():   slot = tail.fetch_add(1) % size; spin until flags[slot] is set.
//   unlock(): clear flags[slot], then set flags[(slot + 1) % size].
//
// Each waiter spins on its own cache line (like MCS, without pointers). FIFO.
//
// Changed 2026-12-03 to the shape of the reference implementations (libslock
// src/alock.c, LiTL src/alockepfl.c):
//   - The holder's slot is kept per thread and per lock (their my_index). It
//     was a static thread_local shared by every instance, so a thread that
//     held two of these locks at once released the wrong slot.
//   - The holder clears its own flag at unlock, not on entering, so taking
//     the lock writes nothing but the tail and the thread's own entry.
//   - Acquire and release on the flags replace the three full fences (the
//     references use plain stores, which have the same order on x86).
//   - The tail is in the allocated region, on its own line.
//
// Rewritten 2026-07-12 from a ring queue with a designated waker (see git
// history), which deadlocked.
//
// The array needs at least num_threads slots, so that no two threads in the
// queue share one. It has one more, so that a thread alone does not clear and
// set the same flag (1 thread, macOS arm64, 2026-12-03: 22.4 against 25.8
// million acquisitions per second), and is rounded up to a power of two so
// that the slot stays right when the counter wraps.
class AndersonMutex : public virtual SoftwareMutex {
public:
    struct Flag {
        std::atomic<bool> may_enter;
    };

    // Read and written by its own thread only.
    struct PerThread {
        size_t slot;
    };

    void init(size_t num_threads) override {
        size_t size = 1;
        while (size < num_threads + 1) size *= 2;
        slot_mask_ = size - 1;

        RegionLayout layout;
        auto tail_handle = layout.reserve_strided_array<std::atomic<size_t>>(1);
        flags_handle_ = layout.reserve_strided_array<Flag>(size);
        threads_handle_ = layout.reserve_strided_array<PerThread>(num_threads);

        region_size_ = layout.total_size();
        region_ = (volatile char *)ALLOCATE(region_size_);

        tail_ = RegionLayout::resolve_strided(tail_handle, region_, 0);
        new (tail_) std::atomic<size_t>{0};
        for (size_t i = 0; i < size; i++) {
            new (flag(i)) Flag{i == 0};   // the lock starts free: slot 0 may enter
        }
        for (size_t i = 0; i < num_threads; i++) {
            new (per_thread(i)) PerThread{0};
        }
    }

    void lock(size_t thread_id) override {
        size_t slot = tail_->fetch_add(1, std::memory_order_relaxed) & slot_mask_;
        per_thread(thread_id)->slot = slot;
        Flag *mine = flag(slot);
        unsigned spins = 0;
        while (!mine->may_enter.load(std::memory_order_acquire)) {
            LockSpinWait(spins);
        }
    }

    void unlock(size_t thread_id) override {
        size_t slot = per_thread(thread_id)->slot;
        // Cleared before the next slot is set: the thread that reuses this
        // slot got there through that hand-off, so it cannot see the old flag.
        flag(slot)->may_enter.store(false, std::memory_order_relaxed);
        flag((slot + 1) & slot_mask_)->may_enter.store(true, std::memory_order_release);
    }

    void destroy() override {
        FREE((void*)region_, region_size_);
    }

    std::string name() override {
        return "anderson";
    }

private:
    Flag *flag(size_t slot) {
        return RegionLayout::resolve_strided(flags_handle_, region_, slot);
    }
    PerThread *per_thread(size_t thread_id) {
        return RegionLayout::resolve_strided(threads_handle_, region_, thread_id);
    }

    volatile char *region_ = nullptr;
    size_t region_size_ = 0;
    size_t slot_mask_ = 0;
    std::atomic<size_t> *tail_ = nullptr;
    RegionLayout::StridedHandle<Flag> flags_handle_{};
    RegionLayout::StridedHandle<PerThread> threads_handle_{};
};
