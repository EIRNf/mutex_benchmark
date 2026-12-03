# Smoke tests for the LD_PRELOAD/DYLD shim: run an unmodified pthread app
# under the shim with several injected locks and verify (a) the app's own
# correctness counters and (b) that interception actually happened.

preload_victim = executable(
  'preload_victim',
  'preload_victim.c',
  dependencies : [shim_thread_dep],
)

# Victim must pass standalone (no shim) — guards against the test app itself
# being broken.
test('preload_victim_baseline', preload_victim, args : ['4', '5000'], timeout : 60)

preload_runner = find_program('run_preload_test.sh')

foreach lockname : ['mcs', 'ticket', 'exp_spin', 'cpp_std']
  test(
    'preload_shim_' + lockname,
    preload_runner,
    args : [
      mutex_preload_shim.full_path(),
      preload_victim.full_path(),
      lockname,
    ],
    depends : [mutex_preload_shim, preload_victim],
    timeout : 180,
  )
endforeach

# Registered sites (Tigon's latch and B+-tree patterns) through each site
# path: [lock, MUTEX_SHIM_SITE_PATH, the path the shim must take].
registered_victim = executable(
  'registered_sites_victim',
  'registered_sites_victim.c',
  dependencies : [shim_thread_dep, shim_dl_dep],
)

test('registered_victim_baseline', registered_victim, args : ['4', '20000'], timeout : 120)

registered_runner = find_program('run_registered_test.sh')

# 'default' leaves MUTEX_SHIM_SITE_PATH unset.
foreach combo : [
  ['hard_spin', 'auto', 'inline'],
  ['hard_spin', 'direct', 'direct'],
  ['hard_spin', 'wrapper', 'wrapper'],
  ['exp_spin', 'default', 'inline'],
  ['exp_spin', 'inline', 'inline'],
  ['exp_spin', 'colocated', 'colocated'],
  ['hard_spin', 'inline', 'inline'],
  ['ticket', 'default', 'colocated'],
  ['ticket', 'auto', 'colocated'],
  ['ticket', 'direct', 'direct'],
  ['ticket', 'wrapper', 'wrapper'],
  ['ticket', 'colocated', 'colocated'],
  ['mcs', 'direct', 'direct'],
  ['mcs', 'wrapper', 'wrapper'],
  ['mcs', 'colocated', 'colocated'],
  ['bakery', 'direct', 'direct'],
  ['bakery', 'colocated', 'colocated'],
  ['clh', 'direct', 'direct'],
  ['clh', 'colocated', 'colocated'],
  ['anderson', 'direct', 'direct'],
  ['anderson', 'colocated', 'colocated'],
  ['hclh', 'colocated', 'colocated'],
  ['ttas', 'colocated', 'colocated'],
  ['cpp_std', 'direct', 'direct'],
  ['cpp_std', 'wrapper', 'wrapper'],
  ['cpp_std', 'colocated', 'colocated'],
]
  test(
    'registered_' + combo[0] + '_' + combo[1],
    registered_runner,
    args : [
      mutex_preload_shim.full_path(),
      registered_victim.full_path(),
      combo[0], combo[1], combo[2],
    ],
    depends : [mutex_preload_shim, registered_victim],
    timeout : 300,
    # One at a time: several spinning victims at once oversubscribe the
    # cores and starve the sleeping locks into timeouts.
    is_parallel : false,
  )
endforeach

# Caller-origin filtering: only mutexes first locked from the victim binary's
# own text segment get claimed (they all are, here — the point is the
# /proc/self/maps / dyld text-range plumbing).
test(
  'preload_shim_scope_app',
  preload_runner,
  args : [
    mutex_preload_shim.full_path(),
    preload_victim.full_path(),
    'mcs',
    'app',
  ],
  depends : [mutex_preload_shim, preload_victim],
  timeout : 180,
)
