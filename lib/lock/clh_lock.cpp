#include "../utils/cxl_utils.hpp"
#include "../utils/region_layout.hpp"

#include "lock.hpp"
#include <atomic>
#include <new>

// CLH queue lock (Craig 1993; Magnusson, Landin and Hagersten 1994).
//
// Rewritten 2026-12-03 after the reference implementations (libslock
// src/clh.c, LiTL src/clh.c): a thread enqueues a node it owns, spins on its
// predecessor's, and at unlock keeps the predecessor's node for its next
// acquisition, because its own is now what the successor spins on. The nodes
// never leave the lock: one per thread plus one that starts as the tail
// (unlocked). Until then every lock() allocated a node and freed the
// predecessor's, and the tail and the node were static, so every instance was
// the same lock.
//
// Which nodes a thread holds is kept per thread and per lock (LiTL's context,
// libslock's clh_local_params), so instances are independent and a thread can
// hold several at once. Unlike LiTL, the holder's node is not stored in the
// lock itself: unlock() finds it by thread id, which saves writing a shared
// line on every acquisition.
class CLHMutex : public virtual SoftwareMutex {
public:
    struct Node {
        std::atomic<bool> successor_must_wait;
    };

    // Read and written by its own thread only.
    struct PerThread {
        Node *mine;         // enqueued by the next (or current) acquisition
        Node *predecessor;  // what this thread waited on; its next node
    };

    void init(size_t num_threads) override {
        RegionLayout layout;
        auto tail_handle = layout.reserve_strided_array<std::atomic<Node*>>(1);
        auto nodes_handle = layout.reserve_strided_array<Node>(num_threads + 1);
        threads_handle_ = layout.reserve_strided_array<PerThread>(num_threads);

        region_size_ = layout.total_size();
        region_ = (volatile char *)ALLOCATE(region_size_);

        for (size_t i = 0; i <= num_threads; i++) {
            new (RegionLayout::resolve_strided(nodes_handle, region_, i)) Node{false};
        }
        for (size_t i = 0; i < num_threads; i++) {
            new (per_thread(i)) PerThread{
                RegionLayout::resolve_strided(nodes_handle, region_, i), nullptr};
        }
        // The extra node is the first predecessor: its successor need not
        // wait, so the lock starts free and the tail is never null.
        tail_ = RegionLayout::resolve_strided(tail_handle, region_, 0);
        new (tail_) std::atomic<Node*>{
            RegionLayout::resolve_strided(nodes_handle, region_, num_threads)};
    }

    void lock(size_t thread_id) override {
        PerThread *self = per_thread(thread_id);
        // The exchange publishes the store below (release) and shows us the
        // predecessor's (acquire): we never read a node before its owner set it.
        self->mine->successor_must_wait.store(true, std::memory_order_relaxed);
        Node *predecessor = tail_->exchange(self->mine, std::memory_order_acq_rel);
        self->predecessor = predecessor;
        unsigned spins = 0;
        while (predecessor->successor_must_wait.load(std::memory_order_acquire)) {
            LockSpinWait(spins);
        }
    }

    void unlock(size_t thread_id) override {
        PerThread *self = per_thread(thread_id);
        Node *released = self->mine;
        // Only this thread still refers to the predecessor's node.
        self->mine = self->predecessor;
        released->successor_must_wait.store(false, std::memory_order_release);
    }

    void destroy() override {
        FREE((void*)region_, region_size_);
    }

    std::string name() override {
        return "clh";
    }

private:
    PerThread *per_thread(size_t thread_id) {
        return RegionLayout::resolve_strided(threads_handle_, region_, thread_id);
    }

    volatile char *region_ = nullptr;
    size_t region_size_ = 0;
    std::atomic<Node*> *tail_ = nullptr;
    RegionLayout::StridedHandle<PerThread> threads_handle_{};
};
