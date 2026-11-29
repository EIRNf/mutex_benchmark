# Probe for `python -m scripts inventory`: the class, code location and heap
# use of every registered lock.
lock_inventory = executable(
  'lock_inventory',
  'lock_inventory.cpp',
  dependencies : [lock_dep, utils_dep, boost_dep, nsync_dep, numa_dep],
)
