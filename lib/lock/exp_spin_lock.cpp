#include "../utils/cxl_utils.hpp"

#include "lock.hpp"
#include <atomic>
#include <time.h>
#include <stdexcept>

    // Test-and-set with exponential back-off (lock.hpp,
    // spin_delay_exponential): each lock() call counts its own failed
    // attempts on the waiting thread's stack. Until 2026-11-29 the counter
    // was shared by every lock and thread and never reset, so after 7
    // failures anywhere this was test-and-set plus yield.
    class ExponentialSpinLock : public virtual SoftwareMutex {
    public:
        void init(size_t num_threads) override {
            (void)num_threads; // This parameter is not used in this implementation
        }

        void lock(size_t thread_id) override {
            (void)thread_id; // This parameter is not used in this implementation

            size_t attempts = 0;
            while (lock_.test_and_set(std::memory_order_acquire)) {
                spin_delay_exponential(attempts);
            }
        }

        // One attempt, never waits. For the preload shim's
        // pthread_mutex_trylock when the lock lives inside the mutex
        // (MUTEX_SHIM_SITE_PATH=inline); the benchmarks do not use it.
        bool trylock(size_t thread_id) {
            (void)thread_id;

            return !lock_.test_and_set(std::memory_order_acquire);
        }

        void unlock(size_t thread_id) override {
            (void)thread_id; // This parameter is not used in this implementation

            lock_.clear(std::memory_order_release);
        }

        void destroy() override {

        }
        
        std::string name() override {
            return "exp_spin";
        }
    private:
        std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
    };

