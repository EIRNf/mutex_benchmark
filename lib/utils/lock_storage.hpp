#ifndef __LOCK_STORAGE_HPP
#define __LOCK_STORAGE_HPP

#pragma once

#include <cstddef>
#include <cstdint>

// Where a lock's memory goes while it is being built: the preload shim's
// co-located site path (MUTEX_SHIM_SITE_PATH=colocated, LOCK_PERFORMANCE_PLAN.md
// "Injection cost", step C) builds a lock in storage the target allocated next
// to the mutex (Tigon: right after a record's metadata), so the lock object
// and the regions its init() ALLOCATEs sit beside the data the lock guards
// instead of in separate heap allocations.
//
// While a thread has an arena active (t_lock_storage), ALLOCATE() takes its
// memory from the arena, and FREE() of memory inside the arena releases
// nothing. With none active, both behave as before (malloc/free, or the
// hardware-CXL allocator). Only the shim activates an arena, around a lock's
// construction, init() and destroy(); the benchmarks never do.
//
// Alignment of what the arena hands out: a block of 64 bytes or more starts
// on a cache line (so per-thread entries padded to a line stay one line
// each), a smaller one on 16 bytes, as malloc would.
struct LockStorageArena {
    enum class Mode : unsigned char {
        // Hand out memory from [base, end); a request that does not fit goes
        // to the heap instead and is counted in `spilled`.
        Place,
        // Hand out nothing (the heap serves every request) and only add up
        // how many bytes Place would use from a base `offset` bytes past a
        // cache-line boundary: how the shim sizes the storage it asks for.
        Measure,
    };

    Mode mode = Mode::Place;
    char* base = nullptr;
    char* end = nullptr;
    std::size_t offset = 0;   // Place: bytes used from base; Measure: virtual offset
    std::size_t spilled = 0;  // Place: requests that went to the heap

    static constexpr std::size_t kLine = 64;

    static std::size_t block_alignment(std::size_t size) {
        return size >= kLine ? kLine : 16;
    }

    static LockStorageArena place(void* storage, std::size_t bytes) {
        LockStorageArena arena;
        arena.mode = Mode::Place;
        arena.base = static_cast<char*>(storage);
        arena.end = arena.base + bytes;
        return arena;
    }

    static LockStorageArena measure(std::size_t misalignment) {
        LockStorageArena arena;
        arena.mode = Mode::Measure;
        arena.offset = misalignment;
        return arena;
    }

    // `size` bytes aligned to `alignment` (a power of two), or nullptr: in
    // Measure mode always (the caller allocates elsewhere), in Place mode
    // when the arena is full.
    void* take(std::size_t size, std::size_t alignment) {
        if (mode == Mode::Measure) {
            offset = align_up(offset, alignment) + size;
            return nullptr;
        }
        uintptr_t at = align_up(reinterpret_cast<uintptr_t>(base) + offset, alignment);
        if (at + size > reinterpret_cast<uintptr_t>(end)) {
            spilled++;
            return nullptr;
        }
        offset = at + size - reinterpret_cast<uintptr_t>(base);
        return reinterpret_cast<void*>(at);
    }

    bool owns(const void* p) const {
        return mode == Mode::Place && p >= base && p < end;
    }

    template <class T>
    static T align_up(T value, std::size_t alignment) {
        return (value + (T)alignment - 1) & ~((T)alignment - 1);
    }
};

// The calling thread's active arena, or nullptr (the usual case).
inline thread_local LockStorageArena* t_lock_storage = nullptr;

// Memory for ALLOCATE(): from the active arena if it has room, else nullptr.
inline void* lock_storage_take(std::size_t size) {
    LockStorageArena* arena = t_lock_storage;
    return arena != nullptr ? arena->take(size, LockStorageArena::block_alignment(size)) : nullptr;
}

// Whether FREE() must leave `p` alone: it lies in the active arena.
inline bool lock_storage_owns(const void* p) {
    LockStorageArena* arena = t_lock_storage;
    return arena != nullptr && arena->owns(p);
}

#endif // __LOCK_STORAGE_HPP
