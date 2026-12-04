# mutex_benchmark

Benchmarking different mutex libraries and implementations

## Installation

Install nsync [here](https://github.com/google/nsync).

The Python driver needs Python 3.11 or newer (experiment configs are TOML,
read with the standard-library `tomllib`). It builds the benchmarks with
Meson and Ninja; `requirements.txt` installs both, and the driver finds them
next to the Python running it, so a virtualenv works without activating it:

```bash
python3 -m pip install -r requirements.txt
```

## Experiment Running

### Config files (`python -m scripts run`)

An experiment is one TOML file: the benchmark, the locks, an optional sweep,
the memory placement, and how to plot. Examples live in `experiments/`.

```bash
python3 -m scripts run experiments/max_threads.toml
python3 -m scripts run experiments/max_threads.toml -o seconds=10 -o sweep.stop=64
python3 -m scripts run -o capture=throughput -o locks.include=spin,mcs \
  -o sweep.var=threads -o sweep.start=1 -o sweep.stop=8 -o sweep.step=1   # no file
python3 -m scripts run experiments/max_threads.toml --print-config        # check, don't run
```

Each run gets its own folder, `data/runs/<timestamp>-<name>/` (or `--dir DIR`;
a max run's name gains its added work and pinning, see below):

| Path | Contents |
|---|---|
| `config.toml` | the fully resolved config; `python -m scripts run <it>` repeats the experiment |
| `run.json` | status (`running`, `complete`, `failed`, `interrupted`), timing, command, git commit and dirty flag, host and `numactl --hardware`, resolved lock list, build flags, the max benchmark's `workload` (and `pinning` order and topology), and how many data points were written (missing ones are listed, with each failure's reason under `failures`); Tigon runs add the submodule commit, `CXLALLOC_BACKEND` (`null` = unset, which Tigon treats as `mmap`), `tigon_injection` (the lock sites, the shim's settings and fence for each lock, and any lock left out with the reason), `tigon_stats` (each point's commits, aborts by cause and per-site contention, also as `tigon_stats.csv`) and `shim_stats` (each point's shim counters, per site) |
| `raw/` | CSVs |
| `plots/` | figures (including `...-fairness.png` and its `.csv`) and speedup tables |
| `logs/` | debug logs, and `<point>.failed.txt` for each point that failed or hung |

Re-plot a recorded run without re-running or repeating any flags; only
`plot.*` settings can change:

```bash
python3 -m scripts plot data/runs/<run-folder>
python3 -m scripts plot data/runs/<run-folder> -o plot.layout=combined -o plot.speedup=ticket
```

**Builds.** Placement `locks` needs a `-Dhardware_cxl` build, so it builds
into `build-hardware_cxl/`; everything else uses `build/`. Switching placement
therefore never forces a full rebuild. `--no-build` (or
`MUTEX_BENCH_SKIP_BUILD=1`) reuses the existing build, and `--build-dir DIR`
picks another folder. Before running, the build is checked: one configured
for the other placement, or built without a conditionally compiled lock you
selected (`nsync`, `umwait`), is rejected.

`-o KEY=VALUE` sets any setting by its dotted key and wins over the file.
Values are read as TOML (`-o plot.show=true`, `-o seconds=2.5`); bare words are
strings, and list settings accept commas (`-o locks.include=spin,mcs`). Unknown
keys are rejected with the closest match. `--print-config` prints the fully
resolved config, which is also a good starting point for a new file.

| Key | Meaning (default) |
|---|---|
| `name` | experiment name (file name) |
| `bench` | `max`, `min`, `grouped`, `tigon`, `tigon_ycsb`, `tigon_tpcc` (`max`) |
| `capture` | `latency`, `throughput`, `rusage` (`latency`) |
| `threads`, `seconds`, `repetitions` | fixed thread count, seconds per run, runs per point (10, 1, 10) |
| `[locks]` `sets`, `include`, `exclude` | lock selection, as `-s/-i/-x` (champions set) |
| `[sweep]` `var`, `start`, `stop`, `step` | inclusive sweep of `threads`, `critical_ns` or `noncritical_ns` (max); `critical_delay`/`noncritical_delay` with `capture = latency` only |
| `[sweep]` `values` | explicit values instead of `start`/`stop`/`step`, for sweeps that are not arithmetic: `values = [1, 2, 4, 8, 16, 24, 48, 72]` (or `-o sweep.values=1,2,4`). A `start` or `stop` beside it trims the list, so `sweep_max` and `-o sweep.stop=N` screens still work |
| `[memory]` `placement`, `node`, `nodes` | see below (`none`) |
| `[workload]` `critical_ns`, `noncritical_ns`, `cs_lines`, `lock_count`, `warmup`, `pin`, `cs_fence` | max benchmark: added work, shared lines the critical section writes, how many locks the threads spread over, warmup, thread pinning, the benchmark's own critical-section fences (none: the roof; 0; 1; 0.5 s; `none`; `false`); see below |
| `[workload]` `groups`, `critical_delay`, `noncritical_delay`, `stagger_ms` | other per-benchmark knobs (`critical_delay`/`noncritical_delay`: legacy busy-loop iterations, `capture = latency` only) |
| `[tigon]` `query`, `protocol`, `partitions`, `partition_ratio`, `warmup_seconds`, `read_write_ratio`, `read_only_ratio`, `cross_ratio`, `cross_partitions`, `keys`, `zipf`, `neworder_dist`, `payment_dist` | Tigon workload (Tigon benches only) |
| `[tigon]` `sites`, `shim_fence` | where the lock is injected (`["latch"]`, the default for new runs; `["btree"]`; `["latch", "btree"]`; `["none"]`, whose only locks can be the pseudo-locks), and the shim's own fences (`auto`, the default: off for locks that pass the fence-free check; `on`; `off`). The pseudo-locks `tigon_baseline` and `uninjected` can be listed in `locks.include`. See "Tigon lock sites" |
| `[plot]` `layout`, `show`, `scatter`, `max_points`, `variability`, `speedup`, `heatmap`, `heatmap_ref`, `stdev`, `averages` | plotting |
| `[output]` `log_level` | console log level (`INFO`) |

**Memory placement** (`[memory]`, or `--placement`/`--numa-node` on the flag CLI):

| `placement` | What lands on `node` | How |
|---|---|---|
| `none` | nothing pinned | plain build, OS default policy |
| `process` | everything the benchmark allocates: lock state, thread stacks, benchmark and Tigon data | each benchmark runs under `numactl --membind=node` |
| `locks` | lock memory | `-Dhardware_cxl` build; lock objects and `ALLOCATE`d regions are `mbind()`-placed via `MUTEX_BENCH_NUMA_NODE` |
| `interleave` | everything the benchmark allocates, its pages alternating over `nodes` | each benchmark runs under `numactl --interleave=nodes`; set `nodes = [0, 2]` instead of `node` (two or more nodes; config files only, no flag) |

With `locks`, every benchmark app places only lock memory; benchmark
bookkeeping (counters, start/stop flags, thread stacks) stays in ordinary
memory. Locks that allocate internally without `ALLOCATE` are not placed:
`yang` and `yang_sleeper` (`new YangMutexHelper`, `malloc`), the other sleeper locks,
and the counting-network locks (`bitonic_bakery`, `periodic_cas`,
`lw_periodic_cas`, `seq_bitonic_cas`, `wf_bitonic_cas`, `wf_bitonic_bakery`,
`hb_bitonic_cas`: `new Balancer[]`, `new Merger`, ...) keep part of their
state in ordinary memory, so their `locks`-placement results are partly
DRAM results (standardizing this is on the plan's to-do list). `process` and
`interleave` place everything. CSV and figure names carry `cxl-hw-nodeN`
(`locks`), `membind-nodeN` (`process`) or `interleave-node0-2` (`interleave`).

`interleave` is for applications whose data is larger than one node, or to
measure a mix of devices: with `nodes = [0, 2]` half of a Tigon database's
pages are DRAM and half CXL. The pages alternate per allocation, so a single
lock's lines may land on either node.

**The max benchmark's workload** (`[workload]`; `--critical-ns`,
`--noncritical-ns`, `--warmup`, `--pin`, `--cs-fence` on the flag CLI). Every thread
acquires one shared lock in a loop.

- **The roof.** With no added work a thread reacquires the lock the moment
  it releases it: the most contention any workload can put on a lock. This
  is the default, and its loop is compiled without any delay code.
- **Added work.** `critical_ns` is a fixed length of busy work inside the
  critical section; `noncritical_ns` is drawn per acquisition, uniformly from
  0 to twice the value, so the value is its mean. Both are calibrated in
  nanoseconds at startup (the data file's metadata line records
  `loops_per_us`), apply to throughput and latency runs alike, and can be
  swept (`sweep.var = "critical_ns"`). The old `critical_delay` and
  `noncritical_delay` (busy-loop iterations) only ever changed latency runs;
  throughput runs ignored them, so they are now rejected there.
- **Shared data.** `cs_lines = K` makes the critical section write one word
  in each of K 64-byte lines (before its `critical_ns` work), so every
  hand-off also moves K lines to the next holder, as the data a real lock
  guards does; without it a hand-off moves only the lock's own lines and
  the benchmark's counter. The lines are lock memory (`ALLOCATE`):
  `placement = "locks"` puts them on the lock's node and
  `MUTEX_BENCH_PLACEMENT=1` reports them. Each line must end equal to the
  number of critical sections, or the run fails with lost updates. It is
  added work: named `lines16`, and not the roof.
- **Many locks.** `lock_count = K` (`--lock-count K`) builds K instances of
  the lock in one table, each followed by the 64-byte line of data it
  guards, and each acquisition takes a lock drawn uniformly at random. About
  threads / K others contend for any one lock, and once the table outgrows
  the caches every acquisition reads a cold lock (and its data) from
  memory: what a database's per-record locks see, and what one hot lock
  never shows. The table is lock memory (`ALLOCATE`, one region), so
  `placement = "locks"` puts all of it on the lock's node. Each lock's
  data line counts its critical sections, and the run fails with lost
  updates unless the lines add up. Throughput capture only, and not with
  `cs_lines` or `cs_fence`; K is 1 to 2^26, named `locks4096`, and not
  the roof. A table larger than `MUTEX_BENCH_TABLE_MAX_MB` (default 4096
  MiB; a slot is the lock rounded up to 64 bytes plus its data line, and
  locks with per-thread state grow with the thread count) is not built: the
  benchmark exits 3 ("lock table too large"), which a suite records as a
  failed point. In this mode a thread-level row's `reacquires` counts
  acquisitions whose lock was last held by the same thread: with many idle
  locks that is mostly chance (about 1 / threads), not a handoff the lock
  declined. Locks that allocate outside `ALLOCATE` (see the placement
  notes above) keep that state outside the table.
- **Declared everywhere.** Added work and pinning are named in the run
  folder (`<timestamp>-<name>-cs200ns-ncs1000ns-lines16-pin-compact`), a suite's run
  keys (`vary = { "workload.critical_ns" = [0, 200] }` gives `max`, the roof,
  and `max-cs200ns`), data and figure file names, every plot title ("Roof: no
  added work" or "Added work: ..."), and run.json's `workload` block.
- **Warmup.** Threads run the workload for `warmup` seconds (default 0.5)
  before counting starts; only the measured window is reported, including
  `capture = rusage`. Run folders from before warmup existed are titled "no
  warmup recorded" when re-plotted.
- **Pinning** (Linux). `pin = "compact"` gives each thread its own physical
  core, filling one NUMA node before the next and using SMT siblings only after
  every core has a thread; `"scatter"` alternates NUMA nodes (sockets first,
  then each socket's sub-NUMA clusters; sockets alone when sysfs lists no
  nodes). More threads than
  CPUs wrap around. The order comes from sysfs and the process's CPU
  affinity; run.json records it with the topology, and each data row records
  the thread's assigned CPU and the CPU and NUMA node it actually ran on.
- **Correctness.** A breach of the critical section aborts the benchmark,
  and a shared counter that disagrees with the completed critical sections
  (lost updates) exits with status 2. The critical section has no fences of
  its own, so the lock alone must order it: a lock missing its acquire or
  release fence loses updates on weakly ordered CPUs (arm64; x86 orders these
  accesses itself, so it cannot show such bugs). `cs_fence = true` restores
  the two fences the benchmark used to add (after the breach check's write
  and before `unlock()`); they hid such locks, so use it only to diagnose a
  failure. Runs recorded before 2026-11-23 always had them, and are titled so. Either way the point is skipped with
  its output in `logs/<point>.failed.txt`, and run.json's
  `data_points.failures` gives each failed point's reason.
- **Fairness.** Every throughput and latency run writes
  `plots/...-fairness.png` and `.csv`: per lock and sweep point, Jain's
  fairness index, the slowest thread's count over the mean, and the share of
  acquisitions that went straight back to the thread that had just released
  the lock (median over repetitions in the figure, every execution in the CSV).

Thread-level data files start with a `# key=value` metadata line and a header
row: `thread_id,seconds,iterations,reacquires,cpu_pinned,cpu_start,cpu_end,node_end`
(`seconds` is the measured window; `-1` where unknown). Older files without
them still load.

### Suites (`python -m scripts suite`)

A suite runs several distinct experiments, each into its own run folder, for
example every experiment in several memory environments. Examples live in
`experiments/suites/`.

```bash
python3 -m scripts suite experiments/suites/placement.toml --list   # plan and time estimate
python3 -m scripts suite experiments/suites/placement.toml
python3 -m scripts suite experiments/suites/placement.toml --only max -o seconds=1
python3 -m scripts suite --resume data/suites/<suite-folder>
```

```toml
name   = "placement"                # default: the file name
cgroup = "/sys/fs/cgroup/a/cgroup.procs"   # optional: join this cgroup before building

[defaults]                          # same keys as an experiment file
capture = "throughput"
locks   = { sets = ["paper"] }
sweep   = { var = "threads", start = 1, stop = 41, step = 4 }

[[environments]]                    # optional; every experiment runs in each one
name   = "cxl"
memory = { placement = "process", node = 1 }

[[environments]]
name    = "cxl-slow"
memory  = { placement = "process", node = 1 }
latency = "ffff"                    # CXL latency register value

[latency_control]                   # needed when an environment sets latency
pci      = "0000:a0:00.0"           # this host's CXL device; verify before use
register = "0xe08.l"                # default

[[experiments]]
bench = "max"                       # named after the bench unless `name` is set

[[experiments]]
file = "../tigon_ycsb.toml"         # start from an experiment file
vary = { "tigon.partition_ratio" = ["threads", "half", "quarter"] }  # one experiment per value
environments = ["cxl-slow"]         # optional: run only in these environments
sweep_max   = { cxl-slow = 25 }     # optional: end the sweep early in some environments
```

A run's settings are layered: `[defaults]`, then the experiment's `file`, its
own keys, its `vary` value, the environment's `memory`, and last the `-o`
overrides. Overrides apply to every run in the suite, even with `--only`, and
every run is validated before anything starts, so a setting that only some
runs accept (such as `tigon.zipf`, YCSB only) belongs in the suite file.

`sweep_max` lowers the sweep's `stop` for the named environments only (it never
raises it), for an experiment that does not fit one environment at the larger
points, such as a Tigon database that outgrows DRAM. The experiment keeps its
name, so `compare` still pairs it across environments (over the points they
share), and `--list` shows the shorter sweep as fewer points. It is applied
before the `-o` overrides, so `-o sweep.stop=...` replaces it.

The suite folder, `data/suites/<timestamp>-<name>/` (or `--dir`), holds
`suite.toml` (the file as given), `suite.json` (the plan, each run's status,
and each session), `suite.log` (everything the runner printed, timestamped),
and one run folder per run at `<environment>/<experiment>/`.
The runner:

- joins the suite's `cgroup`, if set (writing its PID to `cgroup.procs` with
  `sudo`), so builds and benchmarks run inside it; a missing cgroup stops the
  suite before anything runs;
- builds each needed build folder once, before the first run (`--no-build`
  reuses them; each run still checks its build);
- runs each experiment as its own `python -m scripts run` process;
- sets the CXL latency with `setpci` (under `sudo`) before each environment
  that names one, returns to the original value for environments that don't,
  and restores it when the suite ends, including on Ctrl-C or SIGTERM. The
  original value is read before building, so a `sudo` prompt comes while you
  are still at the terminal. Each run's `run.json` records its environment
  and latency under `suite`. Unattended suites need `sudo` not to prompt
  mid-run (for example a `NOPASSWD` rule for `setpci`).

One run's trouble does not stop the suite. Each problem is printed as a
`==> WARNING:` line (also in `suite.log`; `grep WARNING suite.log` lists
them), recorded in `suite.json`, and the suite carries on:

| What happens | Result |
|---|---|
| a benchmark execution crashes or exits non-zero | that point is skipped (its output is saved as `logs/<point>.failed.txt`) and the run goes on; a run where every execution failed is `failed` |
| a benchmark execution hangs | killed after 10x its expected time plus 15 s (at least 30 s); that point is skipped |
| a run fails, or its process is killed (an OOM kill shows as SIGKILL) | the run is `failed` with the reason; the next run starts |
| Ctrl-C during a run | that run is `interrupted`; the suite waits 5 s and starts the next one |
| Ctrl-C again within those 5 s, or SIGTERM | the whole suite stops, restoring the CXL latency |
| the CXL latency cannot be set (e.g. `sudo` timed out) | that environment's runs are `skipped`, not run at the wrong latency |

`--stop-on-failure` instead stops at the first run that does not complete.
Runs that did not complete (including skipped ones) rerun with `--resume`.
A complete run with missing points stays complete; its `run.json` lists the
missing points.

A suite with two or more environments ends by printing the `compare` command
for its folder (see below).

`--resume` continues a suite from its folder (`suite.json` and the prepared
run configs), never the original file: complete runs are skipped, and an
unfinished run's folder is moved to `<run>.attempt-N` before it reruns.
`--only GLOB` (repeatable) selects runs by key, experiment or environment
name, such as `cxl/*`, `max` or `dram`.

### Comparing runs (`python -m scripts compare`)

`compare` plots a suite's runs against each other. With two or more
environments it compares each experiment across them (DRAM vs CXL for the
same lock); `--by experiment` instead compares the experiments within each
environment, for example Tigon's partition ratios.

```bash
python3 -m scripts compare data/suites/<suite-folder>
python3 -m scripts compare data/suites/<suite-folder> --baseline cxl --only max
python3 -m scripts compare data/suites/<suite-folder> --by experiment --only 'cxl/tigon_ycsb-*'
```

It writes to `<suite-folder>/compare/` (or `--out DIR`), replacing earlier
output:

| File | Contents |
|---|---|
| `<group>-throughput.png` | one panel per lock, one line per environment (or experiment): mean and stdev over repetitions |
| `<group>-vs-<baseline>.png` | per environment: mean throughput divided by the baseline's, per lock and sweep point (below 1 = slower) |
| `<group>.csv` | the numbers behind both: `series`, `lock`, sweep value, `mean`, `std`, `n`, `ratio` |
| `summary-vs-<baseline>.png`, `summary.csv` | geometric mean of those ratios over the sweep, per lock and experiment |

The baseline is the first environment (or experiment) unless `--baseline`
names another. Throughput is each run's total over all threads divided by its
seconds, so runs of different lengths compare fairly. Only throughput sweeps
are compared; runs that have not started are skipped, and runs that stopped
early are included with the points they wrote. Both are reported as notes.

### Characterizing every lock (`python -m scripts characterize`)

`experiments/suites/lock_characterization.toml` runs every registered lock
(but the controls and the locks built on request; its header lists
them) on the max benchmark: three workloads (no work, 200 ns critical section
with 1 µs or 10 µs between acquisitions) × the lock's memory in DRAM or on the
CXL node × 1 to 72 threads pinned compactly, 3 repetitions of 3 s (about
3.6 h per environment). `characterize` then profiles each lock and proposes
the best lock of each family:

```bash
python3 -m scripts suite experiments/suites/lock_characterization.toml --only dram
python3 -m scripts characterize data/suites/<suite-folder>
```

It writes to `<suite-folder>/characterize/` (or `--out DIR`):

| File | Contents |
|---|---|
| `summary.md` | the report: proposed champion per family, winners per regime, ties, behaviour groups, failed points |
| `profiles.csv` | per environment × workload × lock: ns per acquisition at one thread and at all cores, peak and where, SMT and oversubscription ratios, fairness at all cores, score, repetition spread |
| `champions.csv`, `families.csv` | per regime × family, and per family over all regimes: the best lock, the runner-up, ties |
| `clusters.csv` | per lock: the behaviour group its throughput profile puts it in, beside its family, ordering and wait policy |
| `points.csv` | every execution: throughput, Jain's index, slowest-thread share, reacquire share |
| `map-<env>-<workload>.png`, `scores.png` | single-thread cost against cost at saturation, coloured by family; every lock's score in every regime |

A lock's score in a regime is the geometric mean, over the thread counts up
to one thread per physical core, of its throughput divided by the median
lock's at that point (1 = typical). Beyond the cores, locks that hand the lock
to a chosen waiter stall whenever that waiter is not running and vary by
orders of magnitude between repetitions, so those points are reported as
robustness (`beyond_worst`, `score_all`) rather than scored. Families come
from `inventory/lock_inventory.csv`; behaviour groups come from the data alone
(average-linkage clustering of log relative throughput, collapsed locks set
apart), compared with families, orderings and wait policies by the adjusted
Rand index. Locks with class-level shared state (unusable as many instances)
and locks whose releaser mostly retakes the lock ("barging") are flagged.

`--save-groups` also writes the groups to `inventory/behaviour_groups.csv`,
using only locks still in the inventory; `python -m scripts inventory
--table-only` then shows them beside each lock's family.

### Lock variants (`python -m scripts variants`)

`lib/lock/variants/` holds copies of our locks with one choice changed to what a
reference library does, and ports of the references' own locks. They exist to be
measured (`LOCK_ALIGNMENT_PLAN.md`): they are compiled only with `-Dinc_variants`,
into folders of their own (`build-variants/`, `build-hardware_cxl-variants/`), and no
set, inventory or normal build includes them. Selecting one is enough to get the
right build:

```bash
python3 -m scripts suite experiments/suites/lock_variants_local.toml \
    -o 'locks.include=["mcs", "mcs+now", "mcs+relaxed", "ref_litl_mcs"]'
python3 -m scripts variants data/suites/<suite-folder>
```

| Name | Meaning |
|---|---|
| `<lock>+<choice>` (`mcs+relaxed`) | `<lock>` with that choice; compared with `<lock>` |
| `<lock>+now` | `<lock>` rebuilt from the variants' template with nothing changed; must tie |
| `ref_litl_*`, `ref_slock_*` | ports of LiTL's and libslock's locks (MIT; notices in `reference_ports.hpp`) |

`lib/lock/variants/registry.hpp` lists them all. `variants` compares each with its
base lock at every point and applies the plan's adoption rule (`scripts/variants.py`
states it), writing `points.csv`, `verdicts.csv` and `summary.md` to
`<suite-folder>/variants/`. A verdict is evidence for a decision; it changes no lock.

**`mcs+localnodes`, the CXL variant.** `mcs` allocates its queue nodes and its tail
together, so with `placement = "locks"` both are on the CXL node. The reference libraries
keep a queue node in its thread's own memory, which is DRAM wherever the lock is. This
variant does that: the tail stays in the lock's `ALLOCATE` region, the nodes go to DRAM.
A contended hand-off writes only nodes, so the difference to `mcs` on the CXL node is
what CXL-resident queue nodes cost.

- In a `-Dhardware_cxl` build the nodes are bound (`mmap` + `mbind`) to the NUMA node of
  the CPU that runs `init()`, and the run aborts if that fails. With
  `MUTEX_BENCH_PLACEMENT=1` both areas are reported: `cxl-region` is the tail,
  `mcs-local-nodes` the nodes. In a normal build the nodes are aligned heap memory and
  the variant should tie with `mcs`.
- **It works within one host only.** A second host sharing the CXL memory cannot reach the
  nodes, and the tail would hand it a pointer it cannot use. On a machine with several
  sockets the nodes all follow `init()`'s socket. It is a measuring instrument, not a lock
  to deploy on shared CXL memory.
- It is not the retired `mcs_local`, which failed the fence-free check and shared its
  state between instances.

**Clusters.** The registered hierarchical locks (`hmcs`, `hclh`, `cohortPTicket`, `hbo`, since
2026-12-04) and the two hierarchical ports group threads by NUMA node: the nodes that have CPUs,
so a CXL node is not a cluster (`lib/lock/cluster_map.hpp`, from Linux's sysfs; one cluster
where no nodes are listed, as on macOS). `hmcs+l3`, `cohortPTicket+l3`, `hclh+l3` and `hbo+l3`
group them by L3 cache instead (groups of 8 thread ids where no L3 is listed). Either way a
thread asks once, at its first `lock()`, and keeps the answer. Pin threads (`pin = "compact"`
or `"scatter"`), or they migrate away from their cluster. `MUTEX_BENCH_CLUSTER_SIZE=K` forces
groups of K thread ids for both kinds, to exercise hand-offs between clusters on a one-node
machine. `build-variants/apps/host_facts/host_facts` prints the map and
how long a spin hint takes.

Checks: `build-variants/tests/lock_variants_test` (two instances at once, also meant for
sanitizer builds), `scripts/fence_check.sh -b build-variants <variant>...`, and
`tests/models/tso_models.py`, which explores the software variants' fences exhaustively under
x86-TSO.

### Lock inventory (`python -m scripts inventory`)

`inventory/LOCK_INVENTORY.md` says what each registered lock is: the class
behind the name (so aliases show), its family, design, ordering guarantee,
measured behaviour group (from `characterize --save-groups`) and wait policy, the atomic read-modify-write instructions its compiled `lock()`
and `unlock()` contain, whether it really yields or blocks, its heap use at
1 / 8 / 64 threads, any state shared by every instance, and known issues.

```bash
python3 -m scripts inventory                          # probe and disassemble build/
python3 -m scripts inventory --build build-x86 --build build   # one column per platform
python3 -m scripts inventory --table-only             # after editing the catalog
```

Three sources go in. `apps/lock_inventory` (built with the other apps) runs
every lock single-threaded in its own process and reports its class, where
its `lock()`/`unlock()` are, and the heap bytes it asks for (counted by a hook
on every allocation, macOS and glibc). `objdump` then follows `lock()` and
`unlock()` through every direct call in the lock library and records the
atomics, fences, spin hints, calls that yield, sleep, block or allocate, and
static or `thread_local` data. `inventory/catalog.toml` holds what only the
source can say; edit it, not the generated files.

Each build folder's facts are saved as `inventory/facts/<os>-<arch>.csv`, and
the table gets a column per saved platform, so running the command on another
host (or compiler) adds to it. Results differ by platform: on x86-64 every
sequentially consistent store compiles to `xchg`, an atomic RMW, while arm64
uses a plain store. The table's "Checks" section lists disagreements between
the catalog and the binaries; `tests/test_inventory.py` fails when there are
any, when a registered lock has no catalog entry, or when the table is stale.

**Writing a software lock** (locks meant to use no atomic read-modify-write;
`rmw_free = true` in the catalog, which the inventory then enforces):

- Shared lock state is plain memory: `volatile`, word-sized, naturally
  aligned, inside the lock's `ALLOCATE` region (so `placement = locks` can
  put it in CXL memory). No `std::atomic` loads and stores: their default
  ordering makes the compiler add instructions (`xchg` on x86).
- Ordering comes only from the fences in `lib/lock/lock.hpp`, each named for
  the place it is needed: `Fence()` after a write that must be visible
  before a following read of another thread's variable; `AcquireFence()` at
  the end of `lock()`; `ReleaseFence()` before the store that releases the
  lock; `StoreFence()` between two stores whose order matters. On x86 only
  `Fence()` is an instruction; on arm64 each is a `dmb`.
- Waiting goes through a policy from `lib/lock/wait_policy.hpp`
  (`template <class Wait> ... Wait w; while (cond) w.pause();`), so the
  same lock can be measured with different ways of waiting.
- No benchmark fences its critical section (max since 2026-11-23, min and
  grouped since 2026-12-02; their throughput before and after is not
  comparable). Only max counts lost updates, so check a lock there: one
  missing its acquire or release fails on arm64 in lock-level mode, and
  `--cs-fence` shows whether fences are what it lacks.

Known problems are also tagged in the lock sources: `TODO(label)` where an
implementation does not match its name, `FIXME(cohort)` where a cohort lock is
incomplete, `TODO(topology)` where a hierarchical lock used a made-up machine
layout (none left since 2026-12-04, when they moved to NUMA nodes).
`LOCK_PERFORMANCE_PLAN.md` lists them.

### Flag CLI (`python -m scripts.main`)

The flag CLI builds the same config and runs the same validation. It keeps
its flat layout: CSVs in `--data-folder` (by default a new timestamped folder
under `data/generated/`) with `config.toml` and `run.json` beside them, and
figures in the folder's `../figs`. `--reuse-data` with the default folder
re-plots the newest run that has data. It is organised into four domain groups. Every group has a primary enum
selector; domain-specific flags only apply within their context.

| Group | Primary selector | Controls |
|---|---|---|
| **run** | `--bench {max,min,grouped,tigon,tigon_ycsb,tigon_tpcc}` | which binary/application executes |
| **capture** | `--capture {latency,throughput,rusage}` | what is measured |
| **graph** | `--plot {auto,faceted,combined,none}` | how results are shown |
| **selection** | `-s/-i/-x`, `--placement` | which locks, where memory goes |

Use `--sweep VAR START STOP STEP` to iterate a variable (`threads`,
`critical-ns`, `noncritical-ns`; or `critical-delay`, `noncritical-delay` with
`--capture latency`) over an inclusive range.

---

### Quick-start examples

**Throughput sweep over thread counts (the most common run):**
```bash
python3 -m scripts.main 8 5 3 \
  --bench max \
  --capture throughput \
  --sweep threads 1 8 1 \
  -s champions
```

**Same sweep, RMW-free lock set (`software_cxl`), faceted plot:**
```bash
python3 -m scripts.main 8 5 3 \
  --bench max \
  --capture throughput \
  --sweep threads 1 8 1 \
  --plot faceted \
  -s software_cxl
```

**Hardware-CXL allocator:**
```bash
python3 -m scripts.main 8 5 3 \
  --bench max \
  --capture throughput \
  --sweep threads 1 8 1 \
  -s hardware_cxl \
  --placement locks \
  --numa-node 1
```

`--numa-node N` is required with `--placement locks` or `process`
(`interleave` needs a config file: `[memory] placement = "interleave"`,
`nodes = [0, 2]`). Choose a memory-bearing
NUMA node that is allowed to the process and is backed by the CXL device on
your host; the runner and benchmark validate that the node exists, has memory,
and is allowed, but do not infer which memory technology backs it. The selected
node is included in CSV and figure names.

For allocation placement diagnostics, set `MUTEX_BENCH_PLACEMENT=1` on the
benchmark command. Hardware-CXL allocations then fault one byte per page and
query `move_pages()` to report the observed node counts by allocation site.
This intentionally changes allocation work and is for placement checks, not
performance measurements.

`cxl_fast_exp` is the CXL-resident exclusive lock adapted from the supplied
fast-exp bridge. It is included in `hardware_cxl`; select it directly with
`-i cxl_fast_exp` when comparing CXL placement:
```bash
python3 -m scripts.main 8 5 3 \
  --bench max \
  --capture throughput \
  --sweep threads 1 8 1 \
  -i cxl_fast_exp \
  --placement locks \
  --numa-node 1
```

**Re-plot from existing CSVs (no re-run):**
```bash
python3 -m scripts.main 8 5 3 \
  --bench max \
  --capture throughput \
  --sweep threads 1 8 1 \
  --plot faceted \
  -s combined_cxl \
  --reuse-data
```
This re-plots the newest run under `data/generated/`. For runs made with
`python -m scripts run`, use `python -m scripts plot <run-folder>` instead.

**Min benchmark sweep:**
```bash
python3 -m scripts.main 8 5 3 \
  --bench min \
  --capture throughput \
  --sweep threads 1 8 1 \
  -s software_cxl
```

**Tigon setup (Linux x86_64 only).** Tigon is a git submodule at `apps/tigon_db_bench/tigon` (pinned commit). Quick start on a fresh Linux machine:
```bash
git clone --recurse-submodules <repo-url> && cd mutex_benchmark    # -b <branch> for a branch
sudo apt install build-essential cmake meson ninja-build clang python3 python3-venv \
  libjemalloc-dev libgoogle-glog-dev libgflags-dev libnuma-dev numactl pkg-config libboost-dev
python3 -m venv venv && venv/bin/pip install -r requirements.txt
meson setup build && meson compile -C build
./apps/tigon_db_bench/build.sh      # inits submodule, applies patches, builds bench_ycsb/bench_tpcc
```
(`python -m scripts run` and `suite` also build what a run needs, Tigon included.) Tigon needs the Boost
headers (`boost/interprocess`, `boost/lockfree`) on the compiler's default include path; with a conda or
micromamba compiler, install them into that environment (`libboost-headers` from conda-forge), where its
glog and gflags are too. The full procedure for the
CXL host, from setup to the DRAM/CXL matrix, is the "Host session" section of `LOCK_PERFORMANCE_PLAN.md`.
Our changes to Tigon (the lock sites below, the `cxlalloc` mmap backend) are kept in
`apps/tigon_db_bench/patches/*.patch` as well as in the fork; `build.sh` applies, in order, the patches the checkout
does not hold yet (the pinned fork commit may hold the first ones).
The patch also selects standalone CXL transport and skips the network round-trip probe. The build is refused on
non-Linux hosts.

**Tigon lock sites.** Tigon's synchronization is not all in pthread mutexes, so the patch makes two places
replaceable, each chosen when Tigon starts (`TIGON_LOCK_SITES`, set by the harness from `tigon.sites`):

| Site | What it is | Taken |
|---|---|---|
| `latch` | every pthread spinlock (the per-record latch of TwoPL, Sundial and the Pasha protocols, `CCHashTable`'s buckets, the Pasha page policies) and `star::SpinLock` (`HashMap`'s stripes) | TwoPL: around each read, write and 2PL lock change of a record (`protocol/TwoPL/TwoPLHelper.h`), one at a time |
| `btree` | the write latch of every node of `common/btree_olc` (the tables of TwoPL and Sundial) | by writers (inserts, splits, removes), and by a thread that finds a node write-locked, which waits in it instead of restarting at once; readers stay optimistic and never take it |

A site that is on uses a pthread mutex, registered with the shim (`mutex_shim_register`); a site that is off is
Tigon's original code. The shim claims only registered mutexes (`MUTEX_SHIM_SCOPE=registered`), each when Tigon
creates it (while loading, for every record and initial node: outside the measured window), sizes each lock for the
workers plus 2 threads, and adds no fences of its own for locks listed as passed in `inventory/fence_check.toml`.
Since 2026-12-01 each registered mutex reaches its lock through a *site path* (`MUTEX_SHIM_SITE_PATH`, below):
`hard_spin` and `exp_spin` are built inside the mutex itself (`inline`); every other lock is built in
storage Tigon allocates right after each record's TwoPL metadata (`colocated`, Tigon patch 0004): the lock object
shares the latch's cache line and its own memory follows. Mutexes Tigon gives no storage (the B+-tree's, the hash
tables' stripes) point to their lock instead (`direct`). `<lock>@direct`, `<lock>@inline`, `<lock>@colocated`
and `<lock>@wrapper` (mutex → shim wrapper → lock, the path of every run before 2026-12-01) in a lock selection
name a path explicitly.
`experiments/suites/shim_paths.toml` measures what each path costs, `experiments/suites/shim_colocated.toml`
what co-location adds.
Two pseudo-locks run Tigon without the shim: `tigon_baseline` with every site off whatever the run's sites (Tigon's
own synchronization as written: glibc's spinlock for the latch, the optimistic B+-tree with its restart back-off),
and `uninjected` with the run's sites on (a glibc mutex there). Listed with the other locks, they are measured
interleaved with them, in the same environment; `plot.speedup = "tigon_baseline"` gives every lock's ratio to the
baseline. On Linux `cpp_std` (std::mutex) is the same glibc mutex through the shim, so `cpp_std` against `uninjected` is the cost
of injection itself. A lock whose instances share state (class-level `static` or `thread_local` members in the
inventory facts; none since `clh` and `anderson` were fixed on 2026-12-03) is left
out of a Tigon run with a warning, recorded in run.json: Tigon needs one independent lock per record and per
B+-tree node. So are the counting-network locks (`bitonic_*`, `periodic_*`) at the `btree` site, where they
hang intermittently (LOCK_PERFORMANCE_PLAN.md, Findings).

What each point records. Tigon's own summary (commits and aborts per second, the aborts split into no-retry,
2PL-lock and read-validation; TwoPL is NO_WAIT, so a faster latch can trade commits for aborts), and each site's
contention over the same measured seconds: latch acquisitions and those that found the latch held; B+-tree write
locks, reads that found a node write-locked, failed upgrades, restarts. Tigon counts these itself
(`common/tigon_lock_sites.h`), the same way whether a site is on or off, so `tigon_baseline` and the injected
locks compare directly; the harness keeps them in run.json (`tigon_stats`) and `tigon_stats.csv` in the run
folder, beside the shim's own counters (`shim_stats`, injected locks only, loading included). The point's
throughput CSV (`raw/`, what the plots and `compare` read) holds Tigon's commits per second times the run's
seconds. Runs recorded before 2026-11-30 hold the rate itself there instead, and 1 for any rate of a million or
more (Tigon prints it as `1.23457e+06`), so their fastest points, often `tigon_baseline` and `uninjected`, read
as zero; `python -m scripts.tigon_stats repair <suite or run folder>` rewrites them from the saved summaries,
then re-plot with `python -m scripts plot <run folder>` and `python -m scripts compare <suite folder>`.

Notes on what the sites measure. TwoPL is NO_WAIT: a transaction that finds a record 2PL-locked aborts rather
than waits, so the latch site measures short latch holds (the lock-bit check and a row copy), and collisions on
them, not 2PL waiting. The B+-tree's version word stays a compare-and-swap (its optimistic readers and scans
validate against it); the injected lock adds the exclusion between writers and every wait, and with the site on
Tigon's restart back-off (pauses, `sched_yield`, random sleeps) is reduced to one pause. YCSB's `rmw` updates
rows in place, so its B+-trees see writes only while loading; TPC-C's NewOrder inserts on every transaction.
Each transaction picks its partition at random, so fewer partitions (`partition_ratio`) put the same work on
fewer records and trees. `experiments/suites/tigon_sites.toml` runs each site on its own and both together, for
YCSB (uniform and Zipf 0.99) and TPC-C (one partition per worker and per four); `experiments/suites/tigon_cxl.toml`
is the DRAM/CXL matrix (six workloads, each chosen for one behaviour, explained in the file). A B+-tree node
removed by a merge is never reclaimed in this Tigon (its epoch-based reclamation is disabled), so a thread waiting
for a writer always finds a valid mutex; if reclamation is turned back on, the deallocator keeps each node's
mutex intact for the same reason.

**Tigon database benchmark sweep (injected locks via LD_PRELOAD):**
```bash
python3 -m scripts.main 8 5 3 \
  --bench tigon_ycsb \
  --tigon-query rmw \
  --tigon-protocol TwoPL \
  --tigon-read-write-ratio 80 \
  --tigon-keys 200000 \
  --capture throughput \
  --sweep threads 1 8 1 \
  -s champions
```

The query is now explicit/configurable for each Tigon run. `--bench tigon` is
an alias for `--bench tigon_ycsb`. YCSB accepts `rmw`, `mixed`, `scan`,
`insert`, and `delete`; TPC-C accepts `mixed`, `first_two`, `neworder`,
`payment`, and `test`. If omitted, the existing defaults are preserved:
YCSB `rmw`, TPC-C `mixed`, and protocol `TwoPL`.
The default YCSB RMW mix has a read/write ratio of 80, meaning 80% reads and
20% updates among generated operations (with a 0% read-only-transaction ratio).

Tigon's workload settings can be changed with `--tigon-*` options. Common
options are `--tigon-partitions N` for a fixed partition count or
`--tigon-partition-ratio {threads,half,quarter}` to derive partitions from
each swept thread count (otherwise partitions track the thread count), and
`--tigon-warmup-seconds N` (otherwise `min(1, run-seconds - 1)`).
YCSB also supports `--tigon-read-write-ratio`, `--tigon-read-only-ratio`,
`--tigon-cross-ratio`, `--tigon-cross-partitions`, `--tigon-keys`, and
`--tigon-zipf`. TPC-C supports `--tigon-neworder-dist` and
`--tigon-payment-dist`. Values and defaults are shown by `--help`.

For example, to run the TPC-C new-order-only workload:
```bash
python3 -m scripts.main 8 5 3 \
  --bench tigon_tpcc \
  --tigon-query neworder \
  --capture throughput \
  --sweep threads 1 8 1 \
  -s champions
```

Every invocation logs its effective workload configuration (including lock,
query, protocol, thread/partition counts, run/warmup duration, and the
workload-specific parameters). The same settings are included in each raw CSV
filename and in the generated figure names, so runs with different Tigon
workloads remain identifiable when using a shared data folder.

The paper comparison lock list is available as `-s paper`:
`bakery`, `boulangerie`, `lamport`, the four linear/tree elevator variants,
`peterson`, `knuth`, `exp_spin`, `ticket`, `mcs`, and `cxl_fast_exp`.

**Tigon/CXL environment check and basic lock comparison:**
```bash
scripts/tigon_cxl_experiment.sh
```
This verifies NUMA/DAX/CXL discovery, builds the project and Tigon, runs
`mmap`, `shm`, and `cxl` allocator smoke tests with bounded timeouts, and
compares a small lock set. Results are written to `data/tigon_cxl/` as
`environment.txt`, `smoke.csv`, `results.csv`, logs, and (when matplotlib is
available) `comparison.png`. Use `--cxl-node N` to add NUMA membind placement,
or `--smoke-only` / `--compare-only` to run a single phase.
Each invocation stores those artifacts below a timestamped run directory.

**DRAM and CXL baselines (`experiments/suites/baseline.toml`):**
```bash
python3 -m scripts suite experiments/suites/baseline.toml --list
python3 -m scripts suite experiments/suites/baseline.toml --only dram -o sweep.stop=8 -o seconds=30
python3 -m scripts suite experiments/suites/baseline.toml --only cxl -o sweep.start=4 -o sweep.step=4
```
Tigon YCSB, max and min on the DRAM node and on the CXL node, plus grouped
(2 groups) on CXL, with the `paper` lock set, 3 repetitions and a 1-64 thread
sweep. Every benchmark runs under `numactl --membind` (`placement =
"process"`), so Tigon's allocations land on the node through its default
`mmap` allocator backend (the bundled archive does not support the native
`cxl` backend). This suite replaces `scripts/run_baseline.sh` and its
`run_dram_baseline.sh` / `run_cxl_baseline.sh` wrappers; the comment at the
top of the file maps each old option.

**DRAM vs CXL matrix (`experiments/suites/matrix.toml`):**
```bash
python3 -m scripts suite experiments/suites/matrix.toml --list
python3 -m scripts suite experiments/suites/matrix.toml -o sweep.stop=64
python3 -m scripts suite experiments/suites/matrix.toml -o locks.sets=champions   # native and Tigon
```
Tigon YCSB (RMW) and TPC-C (mixed) with TwoPL, each with partitions equal to
the swept thread count N, `max(1, N/2)` and `max(1, N/4)`, then max and min,
in a DRAM and a CXL environment. Tigon uses the `tigon` lock set
(`exp_spin`, `ticket`, `mcs`, `cxl_fast_exp`, which passed the two-instance
preload probe) and the native benchmarks the `paper` set. The suite joins the
cgroup of `/sys/fs/cgroup/a/cgroup.procs` before building; remove the
`cgroup` line on hosts without it. To also test adjusted CXL latencies, set
this host's CXL device in `[latency_control]` and uncomment the `cxl-low` /
`cxl-high` environments. Check the PCI address and register for the host
first: the write changes platform PCI configuration. This suite replaces
`start.sh`; the comment at the top of the file maps each old variable and
option.

**Lock-level latency CDF (no sweep):**
```bash
python3 -m scripts.main 4 1 5 \
  --bench max \
  --capture latency \
  -s champions
```

**Speedup table + variability plot:**
```bash
python3 -m scripts.main 8 5 3 \
  --bench max \
  --capture throughput \
  --sweep threads 1 8 1 \
  -s champions \
  --speedup exp_spin \
  --variability
```

Throughput sweeps save both a line graph and a relative-throughput heatmap.
Each heatmap cell is the mean total iterations per run for that lock divided
by the reference lock's mean at the same sweep value, matching the line graph
and speedup table. Values above 1 are faster; grey cells indicate missing
data or a zero reference. The default reference is `exp_spin`; if it is not
selected, the first lock with data is used with a warning. Use
`--heatmap-ref ticket` to choose another selected lock, or `--speedup ticket`
to use the same reference for both the table and heatmap. If an explicitly
chosen reference has no data, the heatmap is skipped with a warning.
Use `--no-heatmap` to save only the line graph, or `--plot none` to disable
plots. Latency and rusage captures do not generate heatmaps.

**Sweep critical-section work (single thread count):**
```bash
python3 -m scripts.main 8 1 5 \
  --bench max \
  --capture throughput \
  --sweep critical-ns 0 2000 250
```

---

### Migration guide — old flag → new flag

| Old CLI flag | New CLI equivalent | Notes |
|---|---|---|
| `--iter-threads S E N` | `--sweep threads S E N --capture throughput` | sweep VAR is positional first arg |
| `--iter-critical-delay S E N` | `--sweep critical-ns S E N --capture throughput` | the old delay never changed throughput runs; `-ns` is nanoseconds, not loop iterations |
| `--iter-noncritical-delay S E N` | `--sweep noncritical-ns S E N --capture throughput` | as above |
| `--thread-level` | `--capture throughput` | |
| `--lock-level` | `--capture latency` (default) | |
| `-r` / `--rusage` | `--capture rusage` | |
| `--faceted` | `--plot faceted` | |
| `--combined` | `--plot combined` | |
| `--skip-plotting` | `--plot none` | |
| `--skip-experiment` | `--reuse-data` | |
| `--scxl` | (removed; emucxl software-CXL allocator dropped) | |
| `--hcxl` | `--placement locks --numa-node N` | |
| `--alloc cxl-hardware` | `--placement locks` | `--alloc` still accepted as an alias |
| `-m` / `--multithreaded` | (removed; it had no effect) | |
| `--low-contention --stagger-ms N` | `--stagger-ms N` | implies staggered start |
| `-a` / `--all` | (removed; default is champions set) | |
| `--info/--warning/--error/--critical` | `-l INFO/WARNING/ERROR/CRITICAL` | |

## Performance Measurement (single-lock, no Python pipeline)

The benchmark binary can be driven directly for quick throughput and
correctness measurements (this is what the 2026-07 numbers in
`ELEVATOR_SET_COMPARISON.md` §7.4/§7.6 were produced with):

```bash
# Build
meson setup build && meson compile -C build

# One run: <lock> <threads> <seconds>; --thread-level prints
# "thread_id,run_time,iterations" per thread AND arms the breach-detecting
# critical section (throws + aborts if mutual exclusion is ever violated).
./build/apps/max_contention_bench/max_contention_bench mcs 4 1.0 --thread-level --csv

# Throughput = sum of column 3 / run time:
./build/apps/max_contention_bench/max_contention_bench wf_bitonic_cas 8 1.0 --thread-level --csv \
  | awk -F, 'NF==3 {sum+=$3} END {print sum " ops/s (1s run)"}'

# Full sweep: locks x thread counts x reps, with a hang timeout
# (gtimeout = GNU coreutils; brew install coreutils on macOS).
for name in mcs ticket exp_spin linear_lamport_elevator wf_bitonic_cas hb_bitonic_cas seq_bitonic_cas periodic_cas; do
  for T in 1 2 4 8; do
    for rep in 1 2 3; do
      out=$(gtimeout -s KILL 10 ./build/apps/max_contention_bench/max_contention_bench \
            "$name" "$T" 1.0 --thread-level --csv 2>/dev/null)
      rc=$?
      if [ $rc -ne 0 ]; then echo "$T $name $rep FAIL(rc=$rc)"; else
        echo "$T $name $rep $(echo "$out" | awk -F, 'NF==3 {s+=$3} END{print s+0}')"
      fi
    done
  done
done
# Take the median of the 3 reps per (lock, T); always include mcs/ticket in
# the same session as controls — absolute numbers drift +/-40% day to day on
# laptops, but same-session ratios are stable.

# Correctness-only sweep (verdict per run: exit 137 = hang/deadlock,
# "was breached" in output = mutual exclusion violation):
gtimeout -s KILL 6 ./build/apps/max_contention_bench/max_contention_bench \
  seq_bitonic_cas 8 0.4 --thread-level --csv > /tmp/out 2>&1
case $? in 137) echo HANG;; 0) grep -q breached /tmp/out && echo BREACH || echo OK;; *) echo "CRASH/BREACH";; esac

# Fairness spread (bounded-overtaking locks): min vs max per-thread iterations
./build/apps/max_contention_bench/max_contention_bench hb_bitonic_cas 8 1.0 --thread-level --csv \
  | awk -F, 'NF==3 {if(min==""||$3<min)min=$3; if($3>max)max=$3} END{print "min="min" max="max" ratio="max/min}'
```

## Injecting locks into existing applications (LD_PRELOAD / DYLD)

`preload/libmutex_preload.{so,dylib}` transparently replaces the pthread
mutexes of an **unmodified, dynamically linked** application with any lock
from this suite (same names as `get_mutex()` / the `-s` selection sets). No
recompilation of the target: on Linux it is injected with `LD_PRELOAD`, on
macOS with `DYLD_INSERT_LIBRARIES` (dyld interposing).

```bash
meson setup build && meson compile -C build

# Convenience wrapper (picks the right env var per platform):
scripts/with_lock.sh mcs ./my_server --port 8080
scripts/with_lock.sh -S -n 64 -s app wf_bitonic_cas ./sqlite_bench

# Raw environment (Linux):
MUTEX_SHIM_LOCK=mcs MUTEX_SHIM_STATS=1 \
  LD_PRELOAD=$PWD/build/preload/libmutex_preload.so ./my_app
```

### How it works

The shim follows the LiTL approach (*"Multicore Locks: The Case Is Not
Closed Yet"*, USENIX ATC'16): on first sight of a `pthread_mutex_t` it
"claims" it by overwriting its first 16 bytes with a magic word plus a
pointer to a wrapper (glibc mutexes are ≥40 bytes, macOS 64), so the hot
path is one atomic load — no hash map. Claimed mutexes never touch the real
pthread implementation again. Threads receive dense ids in
`[0, MUTEX_SHIM_MAX_THREADS)` on first use (recycled at thread exit, so
thread-pool churn is fine — the pool only limits *concurrent* threads).
`pthread_cond_wait` is re-implemented with a per-mutex *shadow* real mutex so
a waiter never sleeps while holding the injected lock; `signal`/`broadcast`
serialize on the shadow, which closes the lost-wakeup window LiTL accepts.
Recursive/errorcheck mutexes are handled by owner/depth emulation in the
wrapper. Process-shared, robust, and priority-protocol mutexes are detected
at `pthread_mutex_init` and left on the real implementation.

A mutex a target *registers* (`mutex_shim_register`) can skip the wrapper,
which costs a dependent load (a cache miss when the mutex is cold) on every
acquisition. `MUTEX_SHIM_SITE_PATH` chooses: `direct` writes
`{magic, lock*, owner}` over the mutex, so the lock is one load away;
`inline` builds the lock in the mutex's own bytes after the magic (32 bytes
on glibc x86-64), so no load is dependent at all, for locks that fit and
allocate nothing in `init()` (`hard_spin`, `exp_spin`); `colocated`
writes direct's header but builds the lock in storage the target allocated
next to the mutex: the target asks `mutex_shim_site_storage("site")` how many
bytes (8-byte aligned; 0 on any other path) and passes them with
`mutex_shim_register_at(m, "site", storage, bytes)`, and the shim places the
lock object there followed by every region its `init()` `ALLOCATE`s
(`lib/utils/lock_storage.hpp`), never freeing that memory; a mutex registered
without storage goes direct. `wrapper` is the general path above; `auto`
(the default) is inline where the lock fits, colocated otherwise. The registered
paths serve plain mutexes, as a site's are: no recursion, no condition
variables (the shim stops the program if a thread waits on one), and
`inline` does not check who unlocks. A registered mutex initialized recursive
or errorcheck goes through the wrapper. Only the wrapper counts
acquisitions; the target counts its own (Tigon's `site_stats`).

### Environment variables

| Variable | Default | Meaning |
|---|---|---|
| `MUTEX_SHIM_LOCK` | *(unset = inert)* | lock to inject (`mcs`, `ticket`, `wf_bitonic_cas`, ...) |
| `MUTEX_SHIM_MAX_THREADS` | `128` | dense thread-id pool; also `init(N)` for every claimed lock. Aborts loudly if exceeded *concurrently* |
| `MUTEX_SHIM_SCOPE` | `all` | `all` = every claimable mutex; `app` = only mutexes first locked from the main executable's text (`MUTEX_SHIM_TARGET_LIBS=substr,substr` widens this); `region` = only mutexes living in tracked `mmap` regions (`MUTEX_SHIM_REGION_FLAGS=shared\|anon\|all`) or `mbind()`-ed NUMA/CXL ranges (Linux); `registered` = only mutexes the target registers with `mutex_shim_register(m, "site")` (found with `dlsym`), each claimed when it is registered (Tigon's lock sites) |
| `MUTEX_SHIM_SITE_PATH` | `auto` | how a registered mutex reaches its lock: `inline` (built in the mutex; `hard_spin`, `exp_spin` only, anything else stops the program), `direct` (the mutex points to it), `colocated` (built in storage the target passes with `mutex_shim_register_at`; direct without it), `wrapper` (as a mutex claimed on first use), `auto` (inline where the lock fits, else colocated). `with_lock.sh -P` |
| `MUTEX_SHIM_STATS` / `MUTEX_SHIM_STATS_FILE` | off / stderr | dump claim/acquisition/cond-wait counters at exit — check `claimed_mutexes`/`shim_acquisitions` to confirm interception actually happened. Also the settings (`scope`, `site_path`, `fence`, `max_threads`), `claimed_at_register` vs `claimed_on_first_use`, `registered_inline`/`_direct`/`_wrapper`/`_colocated`, `colocated_bytes` (the storage each co-located lock takes) and `colocated_spills` (regions that did not fit it: should be 0), `peak_live_threads` (what `MUTEX_SHIM_MAX_THREADS` must cover), `max_rss_kb` (the process's peak resident memory), and per registered site `site.<name>.claimed`, `.acquisitions`, `.found_held` (acquisitions that found the lock held: an approximate contention count) and `.trylock_busy`. Acquisitions are counted on the wrapper only; `passthrough_locks` leaves out the shim's own calls (`system`'s inner glibc mutex) |
| `MUTEX_SHIM_FENCE` | `1` | full fence after acquire / before release. Locks were first validated under fenced critical sections, and some lost critical-section writes on arm64 without it (`missing_fences` in `inventory/fence_check.toml`; since fixed or retired). Disable for locks that pass the fence-free check (`inventory/fence_check.toml`; the Tigon harness does so for them) |
| `MUTEX_SHIM_COND_STRICT` | `1` | `0` reverts to LiTL-level condvar handling (tiny lost-wakeup window, less signal overhead) |
| `MUTEX_SHIM_LOG` / `MUTEX_SHIM_STRICT` | off | per-claim logging / abort instead of degrading on shim errors |

### Caveats & compatibility

- **Semantics**: `pthread_mutex_timedlock` degrades to a blocking lock;
  `trylock` returns `EBUSY` when the mutex is owned but may block briefly
  when racing (the `SoftwareMutex` interface has no native trylock: the
  wrapper and `direct` claim the owner word with a compare-and-swap, then
  wait in the lock); cross-thread unlock returns `EPERM`. Until 2026-12-01
  the wrapper's `trylock` read the owner with a plain load, so two threads
  that each held one claimed mutex and tried the other's could both miss
  the other's owner store and deadlock (`tests/preload/registered_sites_victim.c`,
  "bare" phase, hung it within seconds on arm64; Tigon's B+-tree was saved by
  its own version compare-and-swap). `inline` locks have a native try.
  rwlocks, barriers and `pthread_spin_*`
  pass through untouched. Statically linked targets cannot be intercepted.
- **Unsupported locks**: anything with *type-level* `static`/`thread_local`
  state (the `static_data` and `thread_local` columns of the inventory facts)
  shares it between instances and breaks with many mutexes per process. The
  Tigon harness leaves such locks out. None is left: `clh` and `anderson`
  keep their state per instance since 2026-12-03, and the others were retired
  on 2026-11-29 and 2026-12-02. On
  2026-11-28 every other lock passed a stress test of Tigon's latch and
  B+-tree code under the shim (arm64, 8 threads, ~1000 instances, two held
  at once in the tree, no shim fences for fence-verified locks), the linear
  elevators and `hopscotch` included.
- **Memory**: every claimed mutex gets its own lock instance sized for
  `MUTEX_SHIM_MAX_THREADS` — with `scope=all` an app with many mutexes can
  allocate a lot (bitonic locks are O(N log² N) per instance). Lower
  `MUTEX_SHIM_MAX_THREADS` or narrow the scope. Tigon claims one lock per
  record: YCSB at 32 workers with one partition each is 6.4M latches, about
  1.3 GiB with `ticket` and 14 GiB with `mcs` or `bakery` (the inventory's
  `bytes_N` columns give a lock's size for N threads).
- **macOS**: SIP strips `DYLD_*` from *protected* binaries — injecting works
  for locally built / homebrew binaries, not Apple platform binaries or
  hardened-runtime apps. Note macOS apps often use `os_unfair_lock`/GCD
  internally, which is not interceptable; coverage is higher on Linux.
- **Measuring**: use the app's own throughput metric (or `/usr/bin/time`)
  and always record the shim stats; `MUTEX_SHIM_LOCK=system` gives a
  shim-overhead baseline, running without `MUTEX_SHIM_LOCK` gives a
  passthrough baseline.

Smoke tests: `meson test -C build preload_victim_baseline preload_shim_mcs
preload_shim_ticket preload_shim_exp_spin preload_shim_system
preload_shim_scope_app` (`tests/preload/` — a pure-POSIX victim app
exercising static/dynamic/recursive mutexes, trylock, condvar queue +
ping-pong + gate, thread churn beyond the id pool, and destroy paths).
