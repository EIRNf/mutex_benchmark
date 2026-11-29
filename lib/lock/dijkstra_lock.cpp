#ifndef LOCK_DIJKSTRA_LOCK_CPP
#define LOCK_DIJKSTRA_LOCK_CPP

// "dijkstra" used to be a std::atomic copy of the algorithm (no explicit
// fences; x86 compiled every store as xchg). Since 2026-11-23 it runs the one
// Dijkstra implementation, in dijkstra_nonatomic_lock.cpp
// (LOCK_PERFORMANCE_PLAN.md, Phase 3).
#include "dijkstra_nonatomic_lock.cpp"

using DijkstraMutex = BasicDijkstra<>;

#endif // LOCK_DIJKSTRA_LOCK_CPP
