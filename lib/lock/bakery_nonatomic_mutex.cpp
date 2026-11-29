#ifndef LOCK_BAKERY_NONATOMIC_MUTEX_CPP
#define LOCK_BAKERY_NONATOMIC_MUTEX_CPP

// "bakery_nonatomic" used to be its own copy of the bakery (volatile fields
// and fences, but no release fence in unlock() and an int number). Since
// 2026-11-23 it is an alias of the one bakery in bakery_mutex.cpp, which is
// written the way this copy was meant to be; the name stays registered so
// earlier data remains comparable (LOCK_PERFORMANCE_PLAN.md, Phase 3).
#include "bakery_mutex.cpp"

using BakeryNonAtomicMutex = BakeryMutex;

#endif // LOCK_BAKERY_NONATOMIC_MUTEX_CPP
