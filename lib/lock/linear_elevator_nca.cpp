#ifndef LOCK_LINEAR_ELEVATOR_NCA_CPP
#define LOCK_LINEAR_ELEVATOR_NCA_CPP

// The packed-layout linear elevator (grant flags one byte apart, to measure
// false sharing). Since 2026-11-23 it is the one linear elevator with a
// one-byte stride (LOCK_PERFORMANCE_PLAN.md, Phase 3); it used to be a
// separate copy with two fences fewer.
#include "linear_elevator.cpp"

template <class WakerLock>
using LinearElevatorNCAMutex = BasicLinearElevator<WakerLock, 1>;

#endif // LOCK_LINEAR_ELEVATOR_NCA_CPP
