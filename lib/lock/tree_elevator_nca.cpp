#ifndef LOCK_TREE_ELEVATOR_NCA_CPP
#define LOCK_TREE_ELEVATOR_NCA_CPP

// The packed-layout tree elevator (flags one byte apart, to measure false
// sharing). Since 2026-11-23 it is the one tree elevator with a one-byte
// stride (LOCK_PERFORMANCE_PLAN.md, Phase 3); it used to be a separate copy
// whose flags were std::atomic while the padded copy's were volatile.
#include "tree_elevator.cpp"

template <class WakerLock>
using TreeElevatorNCAMutex = BasicTreeElevator<WakerLock, 1>;

#endif // LOCK_TREE_ELEVATOR_NCA_CPP
