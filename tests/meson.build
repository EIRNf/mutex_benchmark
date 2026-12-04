mutex_factory_smoketest = executable(
  'mutex_factory_smoketest',
  'mutex_factory_smoketest.cpp',
  dependencies : [lock_dep, utils_dep, nsync_dep, numa_dep],
)

test('mutex_factory_smoketest', mutex_factory_smoketest)

ticket_lock_test = executable(
  'ticket_lock_test',
  'ticket_lock_test.cpp',
  dependencies : [lock_dep, utils_dep, nsync_dep, numa_dep],
)

test('ticket_lock_test', ticket_lock_test)

lamport_lock_test = executable(
  'lamport_lock_test',
  'lamport_lock_test.cpp',
  dependencies : [lock_dep, utils_dep, nsync_dep, numa_dep],
)

test('lamport_lock_test', lamport_lock_test)

region_layout_test = executable(
  'region_layout_test',
  'region_layout_test.cpp',
  dependencies : [utils_dep],
)

test('region_layout_test', region_layout_test)

lock_variants_test = executable(
  'lock_variants_test',
  'lock_variants_test.cpp',
  dependencies : [lock_dep, utils_dep, nsync_dep, numa_dep],
)

test('lock_variants_test', lock_variants_test, timeout : 300)

cluster_map_test = executable(
  'cluster_map_test',
  'cluster_map_test.cpp',
)

test('cluster_map_test', cluster_map_test)

subdir('preload')
