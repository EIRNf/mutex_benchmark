#ifndef LOCK_VARIANTS_SOFTWARE_HPP
#define LOCK_VARIANTS_SOFTWARE_HPP

#pragma once

// Variants of the software locks (LOCK_ALIGNMENT_PLAN.md, R6): plain loads and
// stores with explicit fences, no atomic read-modify-write, like the locks
// they come from. Written from the papers and from our own locks; the
// differences tested are those found by reading concurrent-locking.

#include <cstring>

#include "common.hpp"
#include "../burns_lamport_lock.hpp"

namespace variants {

// ─── yang+fences, yang+onefence ──────────────────────────────────────────────
// Yang and Anderson 1995: `yang` with the same tree and the same memory layout,
// and one full fence per level in lock() and one in unlock(), where `yang` has
// five and two. The others order loads among themselves, stores among
// themselves, or the critical section, which x86 does by itself. +fences keeps
// a second one in lock(), after it acknowledges a rival; +onefence does not:
// only waiting follows it, and the store leaves the buffer by itself.
//
//   competitors, tiebreaker, spinner = 0   StoreFence between them
//   ... before the rival is read           Fence (store, then load)
//   rival, tiebreaker, spinner reads       AcquireFence between them: these are
//                                          the orders whose absence deadlocked
//                                          on arm64 (fixed 2026-07-14)
//   the last read before the CS            AcquireFence
//   the CS before competitors = -1         ReleaseFence
//   competitors = -1, then tiebreaker read Fence
//   one level released before the next     ReleaseFence: the next thread may
//                                          write this level as soon as the one
//                                          below it lets it through
//
// tests/models/tso_models.py checks both exhaustively under x86-TSO, for 2
// threads x 3 rounds and 3 threads x 2, and shows that the other two are needed.
template <bool kAcknowledgeFence>
class YangFences : public virtual SoftwareMutex {
    class Tree {
    public:
        Tree(std::size_t threads, std::size_t first) : threads_(threads), first_(first) {
            size_ = sizeof(std::size_t) * threads + sizeof(int) * 3;
            region_ = (volatile char *)ALLOCATE(size_);
            if (region_ == nullptr) throw std::bad_alloc();
            std::memset((void *)region_, 0, size_);
            spinners_ = (volatile std::size_t *)region_;
            competitors_ = (volatile int *)(region_ + sizeof(std::size_t) * threads);
            tiebreaker_ = competitors_ + 2;
            competitors_[0] = -1;
            competitors_[1] = -1;
            *tiebreaker_ = -1;
            if (threads / 2 > 1) below_[0] = new Tree(threads / 2, first);
            if (threads - threads / 2 > 1) below_[1] = new Tree(threads - threads / 2, first + threads / 2);
        }
        ~Tree() {
            delete below_[0];
            delete below_[1];
            FREE((void *)region_, size_);
        }

        void lock(std::size_t thread_id) {
            const int me = static_cast<int>(thread_id);
            const int side = thread_id < first_ + threads_ / 2 ? 0 : 1;
            if (below_[side] != nullptr) below_[side]->lock(thread_id);
            volatile std::size_t *mine = &spinners_[thread_id - first_];
            competitors_[side] = me;
            StoreFence();
            *tiebreaker_ = me;
            StoreFence();
            *mine = 0;
            Fence();  // announced before we look for a rival
            const int rival = competitors_[1 - side];
            AcquireFence();
            if (rival != -1 && *tiebreaker_ == me) {
                AcquireFence();
                volatile std::size_t *theirs = &spinners_[static_cast<std::size_t>(rival) - first_];
                if (*theirs == 0) {
                    *theirs = 1;  // the rival may go on: we set the tiebreaker after it
                    if constexpr (kAcknowledgeFence) Fence();
                }
                lockwait::SpinThenYield wait;
                while (*mine == 0) wait.pause();
                AcquireFence();
                if (*tiebreaker_ == me) {
                    while (*mine != 2) wait.pause();
                }
            }
            AcquireFence();  // this level's reads before the next level, or the critical section
        }

        void unlock(std::size_t thread_id) {
            const int me = static_cast<int>(thread_id);
            const int side = thread_id < first_ + threads_ / 2 ? 0 : 1;
            ReleaseFence();
            competitors_[side] = -1;
            Fence();  // we are gone before we look for a rival
            const int rival = *tiebreaker_;
            if (rival != me) spinners_[static_cast<std::size_t>(rival) - first_] = 2;
            if (below_[side] != nullptr) below_[side]->unlock(thread_id);
        }

    private:
        std::size_t threads_, first_, size_;
        volatile char *region_;
        volatile std::size_t *spinners_;
        volatile int *competitors_, *tiebreaker_;
        Tree *below_[2] = {nullptr, nullptr};
    };

public:
    // With one thread `yang` still runs one level, so this does too.
    void init(size_t num_threads) override { tree_ = new Tree(num_threads, 0); }
    void lock(size_t thread_id) override { tree_->lock(thread_id); }
    void unlock(size_t thread_id) override { tree_->unlock(thread_id); }
    void destroy() override {
        delete tree_;
        tree_ = nullptr;
    }
    std::string name() override { return "yang"; }

private:
    Tree *tree_ = nullptr;
};

// ─── lamport+nofast, lamport+split ───────────────────────────────────────────
// Lamport 1987, as `lamport`, in two steps:
//   +nofast  without the `fast` flag that `lamport` keeps for its try-lock and
//            clears in every unlock(), and the per-thread `held` flag with it
//   +split   that, and x and y on separate lines: x is written by every
//            arrival, y is watched by every waiter
// So +split against +nofast is what the separate lines are worth.
template <bool kSplit>
class LamportVariant : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        num_threads_ = num_threads;
        b_ = region_.allocate(kLine * (num_threads + 2));
        x_ = (volatile std::size_t *)(b_ + kLine * num_threads);
        y_ = (volatile std::size_t *)(b_ + kLine * num_threads + (kSplit ? kLine : sizeof(std::size_t)));
        *x_ = 0;
        *y_ = 0;
        for (std::size_t i = 0; i < num_threads; i++) *b(i) = false;
    }

    void lock(size_t thread_id) override {
        const std::size_t me = thread_id + 1;
        volatile bool *mine = b(thread_id);
        while (true) {
            *mine = true;
            StoreFence();
            *x_ = me;
            Fence();
            if (*y_ != 0) {
                *mine = false;
                while (*y_ != 0) {}
                continue;
            }
            *y_ = me;
            Fence();
            if (*x_ != me) {
                *mine = false;
                AcquireFence();
                for (std::size_t j = 0; j < num_threads_; j++) {
                    while (*b(j)) {}
                }
                AcquireFence();
                if (*y_ != me) {
                    while (*y_ != 0) {}
                    continue;
                }
            }
            AcquireFence();
            return;
        }
    }

    void unlock(size_t thread_id) override {
        ReleaseFence();
        *y_ = 0;
        StoreFence();
        *b(thread_id) = false;
    }

    void destroy() override { region_.free(); }
    std::string name() override { return "lamport"; }

private:
    volatile bool *b(std::size_t i) { return (volatile bool *)(b_ + kLine * i); }
    AlignedRegion region_;
    volatile char *b_ = nullptr;
    volatile std::size_t *x_ = nullptr, *y_ = nullptr;
    std::size_t num_threads_ = 0;
};

// ─── bakery+packed ───────────────────────────────────────────────────────────
// Lamport 1974, as `bakery`, with the numbers and the choosing flags in two
// packed arrays: a scan reads N/8 + N/64 lines instead of N, and arrivals
// disturb each other's scans more.
class BakeryPacked : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        num_threads_ = num_threads;
        const std::size_t numbers = (sizeof(std::size_t) * num_threads + kLine - 1) / kLine * kLine;
        volatile char *base = region_.allocate(numbers + num_threads);
        number_ = (volatile std::size_t *)base;
        choosing_ = (volatile bool *)(base + numbers);
        for (std::size_t i = 0; i < num_threads; i++) {
            number_[i] = 0;
            choosing_[i] = false;
        }
    }

    void lock(size_t thread_id) override {
        choosing_[thread_id] = true;
        Fence();
        std::size_t highest = 0;
        for (std::size_t j = 0; j < num_threads_; j++) {
            const std::size_t number = number_[j];
            if (number > highest) highest = number;
        }
        const std::size_t mine = highest + 1;
        number_[thread_id] = mine;
        StoreFence();
        choosing_[thread_id] = false;
        Fence();
        for (std::size_t j = 0; j < num_threads_; j++) {
            if (j == thread_id) continue;
            while (choosing_[j]) {}
            AcquireFence();
            while (true) {
                const std::size_t theirs = number_[j];
                if (theirs == 0 || theirs > mine || (theirs == mine && j > thread_id)) break;
            }
        }
        AcquireFence();
    }

    void unlock(size_t thread_id) override {
        ReleaseFence();
        number_[thread_id] = 0;
    }

    void destroy() override { region_.free(); }
    std::string name() override { return "bakery"; }

private:
    AlignedRegion region_;
    volatile std::size_t *number_ = nullptr;
    volatile bool *choosing_ = nullptr;
    std::size_t num_threads_ = 0;
};

// ─── knuth+noturn ────────────────────────────────────────────────────────────
// Knuth 1966, as `knuth`, without the store of the turn on entry: the exit
// sets it anyway.
class KnuthNoTurn : public virtual SoftwareMutex {
    enum { kOut = 0, kLooping = 1, kHasLock = 2 };

public:
    void init(size_t num_threads) override {
        num_threads_ = num_threads;
        RegionLayout layout;
        auto turn = layout.reserve<int>();
        auto control = layout.reserve_array<int>(num_threads);
        region_size_ = layout.total_size();
        region_ = (volatile char *)ALLOCATE(region_size_);
        if (region_ == nullptr) throw std::bad_alloc();
        turn_ = RegionLayout::resolve(turn, region_);
        control_ = RegionLayout::resolve(control, region_);
        *turn_ = 0;
        for (std::size_t i = 0; i < num_threads; i++) control_[i] = kOut;
    }

    void lock(size_t thread_id) override {
        const int me = static_cast<int>(thread_id), n = static_cast<int>(num_threads_);
        while (true) {
            control_[me] = kLooping;
            Fence();
            int j = *turn_;
            while (j != me) {   // everyone between the turn and us must be out
                if (control_[j] != kOut) j = *turn_;
                else j = j == 0 ? n - 1 : j - 1;
            }
            control_[me] = kHasLock;
            Fence();
            bool alone = true;
            for (int other = n - 1; other >= 0 && alone; other--) {
                alone = other == me || control_[other] != kHasLock;
            }
            if (alone) break;
        }
        AcquireFence();
    }

    void unlock(size_t thread_id) override {
        ReleaseFence();
        *turn_ = thread_id == 0 ? static_cast<int>(num_threads_) - 1 : static_cast<int>(thread_id) - 1;
        StoreFence();
        control_[thread_id] = kOut;
    }

    void destroy() override { FREE((void *)region_, region_size_); }
    std::string name() override { return "knuth"; }

private:
    volatile char *region_ = nullptr;
    std::size_t region_size_ = 0;
    volatile int *turn_ = nullptr, *control_ = nullptr;
    std::size_t num_threads_ = 0;
};

// ─── szymanski+2to4 ──────────────────────────────────────────────────────────
// Szymanski 1988, as `szymanski`, going from the waiting room (2) straight to
// 4. Yields on every failed check, as `szymanski` does.
class Szymanski2To4 : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        num_threads_ = num_threads;
        region_size_ = sizeof(int) * num_threads;
        flags_ = (volatile int *)ALLOCATE(region_size_);
        if (flags_ == nullptr) throw std::bad_alloc();
        for (std::size_t i = 0; i < num_threads; i++) flags_[i] = 0;
    }

    void lock(size_t me) override {
        flags_[me] = 1;
        Fence();
        for (std::size_t j = 0; j < num_threads_; j++) {
            while (j != me && flags_[j] >= 3) sched_yield();
        }
        flags_[me] = 3;
        Fence();
        bool others = false;
        for (std::size_t j = 0; j < num_threads_ && !others; j++) others = j != me && flags_[j] == 1;
        if (others) {
            flags_[me] = 2;
            Fence();
            while (!door_open()) sched_yield();
        }
        flags_[me] = 4;
        Fence();
        for (std::size_t j = 0; j < me; j++) {
            while (flags_[j] >= 2) sched_yield();
        }
        AcquireFence();
    }

    void unlock(size_t me) override {
        for (std::size_t j = me + 1; j < num_threads_; j++) {
            while (true) {
                const int flag = flags_[j];
                if (flag != 2 && flag != 3) break;
                sched_yield();
            }
        }
        ReleaseFence();
        flags_[me] = 0;
    }

    void destroy() override { FREE((void *)flags_, region_size_); }
    std::string name() override { return "szymanski"; }

private:
    bool door_open() const {
        for (std::size_t j = 0; j < num_threads_; j++) {
            if (flags_[j] == 4) return true;
        }
        return false;
    }
    volatile int *flags_ = nullptr;
    std::size_t region_size_ = 0;
    std::size_t num_threads_ = 0;
};

// ─── linear_bl_elevator+struct ───────────────────────────────────────────────
// The linear elevator with a thread's waiting flag and its grant flag on one
// line of its own (Buhr, Dice and Hesselink 2018), where ours packs the
// waiting flags. Everything else, the exit fence included, is ours: that fence
// also puts the release of the waker lock before the scan for waiters. Without
// it a thread can find the waker lock taken and not be seen by the scan, and
// wait with no leader (shown in tests/models/tso_models.py).
class LinearBlElevatorStruct : public virtual SoftwareMutex {
    struct Entry {
        volatile bool waiting;
        volatile bool granted;
    };

public:
    void init(size_t num_threads) override {
        num_threads_ = num_threads;
        const std::size_t entries = kLine * (num_threads + 1);
        entries_ = region_.allocate(entries + BurnsLamportMutex::get_cxl_region_size(num_threads));
        for (std::size_t i = 0; i <= num_threads; i++) {
            entry(i)->waiting = false;
            entry(i)->granted = i == num_threads;   // the last entry is the free flag
        }
        waker_.region_init(num_threads, entries_ + entries);
    }

    void lock(size_t thread_id) override {
        Entry *mine = entry(thread_id);
        mine->waiting = true;
        lockwait::SpinThenYield wait;
        if (waker_.trylock(thread_id)) {
            Fence();
            Entry *free_flag = entry(num_threads_);
            while (!mine->granted && !free_flag->granted) wait.pause();
            free_flag->granted = false;
            waker_.unlock(thread_id);
        } else {
            while (!mine->granted) wait.pause();
        }
        mine->granted = false;
        AcquireFence();
    }

    void unlock(size_t thread_id) override {
        entry(thread_id)->waiting = false;
        Fence();
        for (std::size_t offset = 1; offset < num_threads_; offset++) {
            const std::size_t next = (thread_id + offset) % num_threads_;
            if (entry(next)->waiting) {
                entry(next)->granted = true;
                return;
            }
        }
        entry(num_threads_)->granted = true;
    }

    void destroy() override { region_.free(); }
    std::string name() override { return "linear_bl_elevator"; }

private:
    Entry *entry(std::size_t i) { return (Entry *)(entries_ + kLine * i); }
    AlignedRegion region_;
    volatile char *entries_ = nullptr;
    BurnsLamportMutex waker_;
    std::size_t num_threads_ = 0;
};

}  // namespace variants

#endif  // LOCK_VARIANTS_SOFTWARE_HPP
