#include "lock.hpp"
#include <atomic>

// Test-and-test-and-set lock (Rudolph and Segall, ISCA 1984; measured by
// Anderson, IEEE TPDS 1990), after LiTL's src/ttas.c.
//
// A waiter reads until the lock looks free and only then tries the exchange,
// so waiters share the line instead of taking it from each other and from
// the holder, as test-and-set (hard_spin) does. There is no back-off: every
// waiter tries at once when the lock is released. libslock's ttas.c and
// LiTL's ttasepfl.c add a random one.
//
// The spin hint follows LiTL; like hard_spin it never yields.
class TTASLock : public virtual SoftwareMutex {
public:
    void init(size_t num_threads) override {
        (void)num_threads;
    }

    void lock(size_t thread_id) override {
        (void)thread_id;

        while (true) {
            while (locked_.load(std::memory_order_relaxed)) {
                LockSpinHint();
            }
            if (!locked_.exchange(true, std::memory_order_acquire)) {
                return;
            }
        }
    }

    void unlock(size_t thread_id) override {
        (void)thread_id;

        locked_.store(false, std::memory_order_release);
    }

    void destroy() override {}

    std::string name() override {
        return "ttas";
    }

private:
    std::atomic<bool> locked_{false};
};
