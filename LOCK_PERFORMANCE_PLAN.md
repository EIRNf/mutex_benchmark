# Lock performance analysis: plan and progress

Goal: a concrete, reproducible picture of where every lock falls in
performance, and groupings derived from measurements rather than from design
intent. The earlier groupings (`scripts/constants.py` series and sets, the
champion tables in `COUNTING_LOCKS.md` and `ELEVATOR_SET_COMPARISON.md`) rest
on evidence that cannot support them (see "Why the old evidence is not
enough"), so the benchmark is fixed first, then measured in stages on the
Linux CXL host, then the groups are rebuilt from the data.

This file is the single record of the plan, the decisions and the progress.
It is updated as the work proceeds; see "Keeping this file current".

## Status

| Phase | What | Status |
|---|---|---|
| 0 | Fix the max benchmark | done; pinning, warmup and the fence-free check confirmed on the CXL host by Stage A's data (audit 2026-12-02). Open: the pinned old/new roof check |
| 1 | Inventory of what each lock is | done; rerun 2026-12-02 after the pruning (46 locks), 2026-12-03 for `ttas` and the rewritten `clh`, `hclh`, `anderson` (47 locks, macOS) and 2026-12-04 for the four hierarchical locks (macOS). The Linux facts are the host's from 2026-11-30, not rerun: stale or missing for those eight |
| 2 | Fence correctness | arm64 sweep done 2026-11-23 and repeated on the pruned library 2026-12-02 (same verdicts: 3 sleepers fail, `hbo` hangs, the rest pass); the sleepers' missing fences added the same day, they pass now, and `hbo`'s hang fixed, so every lock built on this Mac but the controls passes; x86 attempt on the host inconclusive (the control passes there), kept informational. No benchmark fences its critical section any more (2026-12-02; max keeps the opt-in `--cs-fence` diagnostic). Open: the static review |
| 3 | Consolidate the software locks, and the Phase 1 fixes | done but for three open items: fence points in the catalog, the fence trims on the host, the sleepers (Phase 4) |
| 4 | Wait policies | planned 2026-12-02 (user), not started; the interface and spinning policies exist (Phase 3) |
| 5 | Correctness check on the target host | partly: Stage A found no lost update in 8,660 fence-free thread-level runs on the host (pre-pruning library), 55 hangs. Open: lock-level repeated runs on the pruned library |
| 6 | Measurements (stages A, B, C, D) | A: CXL complete (3 repetitions, 1-72 threads), DRAM only a 1 s, 1-repetition, 1-12 thread screen, both on the pre-pruning library; on the pruned library, the first full run (2026-12-03) was disturbed (CPUs 8 and 10 taken by other work); the second, on `1422c81` (2026-12-03 10:05-17:42Z), is usable at 1-32 threads in both environments (Findings). B, C: not started. D: `tigon_cxl` full matrix complete (36/36 runs, 2026-11-30) and analysed; D2 `shim_paths` and D3 `shim_colocated` screened and analysed |
| 7 | Analysis | `characterize` (first version) applied to the CXL data; DRAM compared with it (Findings). Open: bootstrap intervals, latency, hardware counters, the pruned library's data |
| 8 | Act on the results | the alias names are gone (pruning, 2026-12-02); `CHAMPIONS_SET` rebuilt from Stage A (2026-12-03, user). Open: the other sets, the champion tables in the docs |

Phases 2–4 were inserted on 2026-11-23 (see the decisions log); the old
Phases 2–5 are now 5–8.

**Next** (rewritten 2026-12-02; the history it replaced is in Findings and the progress log):

1. **Full Stage A on the pruned library: done** (second run, 2026-12-03, `1422c81`,
   `data/20261203T100503573411-lock_characterization`; Findings). Its medians at 1-32
   threads are the reference for the current locks; 48 and 72 threads are not a ranking.
   **Second host (2026-12-03):** one Intel Xeon 6787P, 86 cores / 172 CPUs, sub-NUMA
   clustering on (nodes 0 and 1 are the two halves of one socket), node 2 = 8 GB of CXL
   memory. The smoke suite (`experiments/suites/xeon6_smoke.toml`) ran 2026-12-04
   (Findings). **Next on that host: `experiments/suites/xeon6_full.toml`** (written
   2026-12-04; about 14.4 h of benchmark time plus builds and Tigon loads; its header
   says how: clock fixed to performance with turbo off, 3 repetitions, a short
   `--only 'node0-process/zoo*'` check first). It adds the roof of every lock to 256
   threads on each memory, contention and critical-section sweeps, shared lines, the
   many-locks mode (`workload.lock_count`), and Tigon on node 0, 1, 2 and interleaved
   0+2 memory, every focus lock inside Tigon, contended TPC-C payment and a database
   size sweep. Since 2026-12-04 the hierarchical locks use the real NUMA nodes there,
   and max can write K shared lines inside the critical section (`workload.cs_lines`).
2. **Decisions waiting for the user:** the native try-lock proposal
   (Claude Doc); Phase 4's two open questions (`park`; RMW in policies); whether to build
   the separate new locks (`LOCK_ALIGNMENT_PLAN.md`, section 7, question 5).
   **On the host, ready to run:** `experiments/suites/lock_variants.toml` (smoke first, then
   about 11.3 h; its header says how), the one run that decides which variants of
   `LOCK_ALIGNMENT_PLAN.md` are adopted. Its analysis is `python -m scripts variants`.
3. **Then:** regenerate the behaviour groups (`characterize --save-groups`);
   Phase 8's sets and champion tables, including the TODO on the seven locks in
   no set; Phase 4 stages W0 onward, Stage B/C, TwoPL waiting.
4. **TODO (user, 2026-12-04): standardize allocation across all the locks**, so that
   every byte of a lock's state goes where the run configuration says (Phase 3,
   "Standardize lock allocation"). Until then `placement = "locks"` results for
   `yang`, the sleepers and the counting-network locks are partly DRAM results.
5. **Known lock bugs:** hangs in `tree_lamport_elevator` and `tree_bl_elevator`
   (once each at 2 threads, CXL roof; none in the second full run), `lw_periodic_cas`
   (12-16, each time on a disturbed host, once more in the second full run),
   `yang_sleeper` (32, before its fences were added: not retested on the host),
   `burns_lamport` (72). Fixed 2026-12-03 by rewriting it: `hclh` starved
   threads. Fixed 2026-12-02: `hbo`'s
   hang and the three sleepers that lost updates fence-free.

Rules: ask the user before changing lock code, the shim or the Tigon patches,
or before a long host run. Check free memory on both nodes before one.

## Host session (the CXL machine)

For whoever works on the Linux CXL host, person or agent. Everything needed
is in this file and the README; nothing else from earlier sessions carries
over. Rules: do not change lock code or the Tigon patches without asking the
user; record every result here (a dated progress-log line, findings with
evidence) and commit and push to the branch; `data/` is gitignored, so name
the run folders in the log and copy them back with `rsync` when asked.

1. **Set up.**
   ```
   git clone -b investigate/cxl-allocation-placement --recurse-submodules git@github.com:EIRNf/mutex_benchmark.git
   cd mutex_benchmark
   sudo apt install build-essential cmake meson ninja-build clang python3 python3-venv \
     libjemalloc-dev libgoogle-glog-dev libgflags-dev libnuma-dev numactl pkg-config libboost-dev
   python3 -m venv venv && venv/bin/pip install -r requirements.txt
   meson setup build && meson compile -C build
   ./apps/tigon_db_bench/build.sh build/apps/tigon_db_bench
   ```
   `build.sh` must report each `patches/*.patch` as applied or already
   applied (0001 to 0004).
2. **Record the host** under Findings: `lscpu`; `numactl --hardware` (the
   CXL node has memory and no CPUs; note the distances and free memory per
   node); kernel; CPU governor, turbo and SMT. Which cores are on the socket
   nearest the CXL device: Tigon pins its threads to cores 0, 1, 2, ... in
   OS order, so those must be the near cores.
3. **Tests and facts.** `venv/bin/python -m unittest discover -s tests -p
   'test_*.py'`; `ninja -C build test`. Then `ninja -C build
   apps/lock_inventory/lock_inventory` and `venv/bin/python -m scripts
   inventory --no-build`: commit `inventory/facts/linux-x86_64.csv` and the
   regenerated table; its Checks must stay empty.
4. **Fence-free check on x86** (Phase 2 on the host): `scripts/fence_check.sh
   > fence-x86.txt` (every lock, about 15 minutes). The x86 run is valid only
   if `unfenced_ticket` fails lock-level; its source says x86 ordering hides
   the missing fences, so if it passes, record the run as inconclusive and
   pause for a decision before step 5. The user chose to keep the result
   informational and continue on 2026-11-30. Record any other failure or hang
   in Findings. Add a `[[checks]]` entry for `linux-x86_64` to
   `inventory/fence_check.toml` only for an accepted check.
5. **Pinning smoke test** (Phase 0 on the host): `venv/bin/python -m scripts
   run -o capture=throughput -o locks.include=ticket -o sweep.var=threads -o
   sweep.start=1 -o sweep.stop=4 -o sweep.step=1 -o workload.pin=compact -o
   seconds=0.5`; check run.json `pinning` and the CSVs' `cpu_*`/`node_end`.
6. **Tigon check.** `venv/bin/python -m scripts run experiments/tigon_tpcc.toml
   -o tigon.sites=latch,btree -o locks.include=ticket,tigon_baseline -o
   seconds=3 -o repetitions=1 -o sweep.stop=8`. In its run.json: `shim_stats`
   per point with `claimed_on_first_use` 0, `peak_live_threads` within
   `max_threads`, `site.latch` and `site.btree` claims above 0 (ticket only);
   `tigon_stats` per point with `commits_per_s` above 0 and `site_stats`
   for both locks (the baseline counts too). `tigon_stats.csv` in the run
   folder.
7. **The DRAM/CXL matrix** (`experiments/suites/tigon_cxl.toml`; its comments
   explain each workload). Set its two `node` values for this host, retain
   `sweep.stop = 47` per the user's decision, and check the CXL node's free
   memory against the estimate in the file. Then screen:
   `venv/bin/python -m scripts suite experiments/suites/tigon_cxl.toml
   -o seconds=2 -o repetitions=1`. Look in suite.json and each run.json for
   failed or hung points (their reasons are recorded). Stop, show the screen
   results, and ask the user before starting the full matrix (about 10 h of
   benchmark time, more with Tigon's loading). If the screen hits an OOM,
   pause before retrying it or starting the full matrix. Afterwards:
   `venv/bin/python -m scripts compare
   <suite folder>` (DRAM against CXL, per lock), each run's speedup table
   against `tigon_baseline`, and each run's `tigon_stats.csv`.
8. **Report** under Findings, per workload and environment: which locks beat
   `tigon_baseline` at the latch, at the B+-tree and at both; how CXL memory
   changes that; the abort rates and per-site contention behind it; the
   injection cost (`system` against `uninjected`); every failure or hang.
9. Then the remaining host items: the pinned old/new roof check (Phase 0,
   now also for the Phase 3 locks) and the fence trims (Phase 3).

## Keeping this file current

- **With every change that completes a step:** tick its box in the same
  commit and add a line to the progress log (date, what changed, anything
  learned). Commit hashes go into the log in the next update, since a commit
  cannot name itself.
- **After every measurement stage:** add the suite folder, the host and its
  state (governor, turbo, SMT), and a short summary of the results under the
  stage, plus a progress log line.
- **When a decision is made or changed:** add it to the decisions log with
  the date and who made it. Do not rewrite old entries; add a new one.
- **When a finding contradicts an assumption:** add it to "Findings" with the
  evidence (run folder, figure), and update the hypothesis table.
- **At the start of a working session:** read "Status" and "Next", and update
  them if they are stale.
- Keep "Status" and "Next" short; detail belongs in the checklists and logs.

## Why the old evidence is not enough

| Problem | Evidence | Consequence |
|---|---|---|
| Throughput mode ignored `--critical-delay` / `--noncritical-delay` | Delays only existed in latency mode (`max_contention_bench.cpp`, old lines 117 and 124); throughput runs use `--thread-level` (`settings.py`). Ticket at 2 threads: 3.6M, 4.4M, 3.7M iterations with no delay, critical 100000, non-critical 100000 | Every throughput number is the same maximum-contention case; any throughput sweep over a delay measured noise |
| Large noise | The three runs above are one workload and differ by about 20%. The docs report ±30–40% between sessions, from the median of 3 one-second runs | Differences under about 1.5× in the doc tables are not established |
| 4P+4E Mac, threads not pinned | `COUNTING_LOCKS.md` §3, `ELEVATOR_SET_COMPARISON.md` §7.8; no affinity code in the benchmark | Points at 8 threads and above mostly measure scheduling; §7.8's own caveat says so |
| Wait policy differs and is not recorded | Spin-then-yield (`LockSpinWait`) in ticket, MCS, CLH, cohort/hierarchical, elevators; the network locks have their own; bakery, lamport, peterson, knuth, dijkstra spin without yielding | "Families separate by regime" is confounded with yield vs no-yield |
| Hierarchical locks never see the real topology | cohort locks and hbo use `thread_id % N` (N = 2 or 4); HMCS hard-codes 8 threads/core, 16 cores/socket, 8 sockets; HCLH maps every thread to the main thread's socket (`HCLH_lock.cpp:119`) | The hierarchical group has never been tested as hierarchical |
| Two names run another design | `lw_bitonic_cas` is `seq_bitonic_cas`; `lw_bitonic_bakery` is `wf_bitonic_bakery` (`linearizable_counting_lock.hpp:84,87`) | `CHAMPIONS_SET`'s Design A representative is Design B |
| Lost updates did not fail a run | Counter mismatch printed to stderr, exit 0 | A broken lock produced a valid-looking point |
| The harness fenced every critical section | `criticalSection()` fenced after its write and the max benchmark fenced again before `unlock()`; the min benchmark too ("required for any impl") | Locks missing their own acquire or release fences passed every correctness sweep (found 2026-11-23) |
| Latency mode on Linux contained another lock | `rand()` (glibc takes a lock) twice per iteration, plus a clock read and a vector append per acquisition | Latency numbers partly measured glibc |

The max benchmark measures handoff and acquire cost only: one lock, a
critical section touching one shared cache line, preemption only when
threads outnumber cores. With no added work it is the **roof**: the most
contention any workload can put on a lock. That case stays exactly as it
is; runs with added work are a separate, labelled family of measurements.

## Phase 0: fix the max benchmark

Every new behaviour sits behind a config key; with the keys unset, a run is
the roof as before (plus warmup, which every new run gets).

- [x] **Warmup in every run.** `workload.warmup` (seconds, default 0.5).
      Threads run the workload, then counting starts; only the measured
      window is reported. Per-thread counters are thread-local during the
      run (no shared, unpadded stats lines in the critical section).
- [x] **Critical and non-critical work in nanoseconds.**
      `workload.critical_ns` (fixed length) and `workload.noncritical_ns`
      (uniform random, mean = the value), calibrated busy work, in both
      capture modes. With both unset the roof's loop has no delay code.
      The old `critical_delay` / `noncritical_delay` (busy-loop iterations,
      latency mode only) stay for latency runs and are rejected for
      throughput, where they never did anything. `rand()` replaced by a
      per-thread generator.
- [x] **Delays declared.** The run folder name, suite run key, data file
      names, plot titles and run.json all state the added work (e.g.
      `cs200ns-ncs1000ns`); the roof is titled as the roof.
- [x] **Pinning.** (Smoke-tested on the CXL host 2026-11-30; in Stage A all 167,006 threads ended on their assigned CPU.) `workload.pin = none | compact | scatter` (Linux). The
      CPU order comes from sysfs topology: compact fills one socket's
      physical cores, then the next socket, then SMT siblings; scatter
      alternates sockets. Each thread's assigned CPU and the CPU and NUMA
      node it ran on are in the data; the order and topology are in run.json.
- [x] **Correctness.** A counter mismatch (lost update) exits non-zero, so
      the point is recorded as failed with its output kept; run.json lists
      each failed point's reason.
- [x] **Fairness.** Per-thread same-thread reacquire counts in the data. Every
      run that has per-thread counts writes a fairness figure and CSV
      (Jain's index, slowest thread's share, reacquire share).
- [x] **Config keys, flag CLI and README** updated.
- [x] **Hierarchical topology: deferred (TODO).** No environment to test them
      in yet. `TODO(topology)` comments mark each place: cohortTicket,
      cohortMCS, cohortTAS, cohortPTicket, hbo, HMCS, HCLH. Until fixed, the
      hierarchical locks are measured as flat locks and labelled so.
      **Done 2026-12-04** for the four kept (`hmcs`, `hclh`, `cohortPTicket`,
      `hbo`; the cohort TAS/ticket/MCS locks were pruned): clusters are the NUMA
      nodes with CPUs, taken at a thread's first `lock()`.
- [x] **Second pass: behaviour is consistent** (macOS, 2026-11-20; see
      Findings for the numbers). Old vs new binary on the roof, interleaved,
      7 reps × 1 s, ticket/mcs/exp_spin/bakery at 1/2/4/8 threads: equal
      within noise except two explained shifts. Delay calibration within 3%
      from 500 ns up. Negative controls: `null` fails every multi-thread
      point (breach abort in throughput mode, exit 2 "LOST UPDATES" in latency
      mode), and run.json gives the reason. Fairness: ticket and mcs have
      Jain = 1.00 and reacquire share 0.00 at 2–8 threads, as a FIFO lock
      should. **Still to repeat on the CXL host, pinned:** this Mac's noise
      (old binary's run-to-run CV up to 45% at 8 threads) is too high for a
      tighter statement.

Follow-ups noted but not in Phase 0: warmup for the min and grouped
benchmarks; latency mode still reads the clock and appends to a vector per
acquisition (a histogram would be cheaper); `capture = rusage` has no
per-thread counts, so it gets no fairness figure.

## Phase 1: inventory of what each lock is

One table in the repo covering all registered names (`bench_utils.cpp`):
`inventory/LOCK_INVENTORY.md`, generated by `python -m scripts inventory`
(see the README) from a probe app, the disassembly, and
`inventory/catalog.toml`. Facts are saved per platform in
`inventory/facts/`; so far `darwin-arm64` and `darwin-x86_64` (both Apple
clang 17, this Mac; x86-64 built with `-arch x86_64`, probe run under
Rosetta).

- [x] Implementation behind each name; aliases collapsed. The probe reports
      each name's dynamic class: 92 names, 90 implementations at the time (46 names since the pruning).
- [x] Family or design; controls (`null`, `broken`) marked. Families follow
      the `constants.py` series, with two corrections from reading the code
      (`elevator` is a queue lock; `threadlocal_ticket` is not a ticket lock
      but is kept under ticket).
- [x] Atomic read-modify-write used, from the disassembly of everything
      `lock()` / `unlock()` reach through direct calls (virtual calls that
      the disassembly cannot resolve are named in the catalog's `follow`).
      Seq_cst fences (`lock add $0,(%rsp)`, `dmb`) are counted separately.
- [x] Wait policy and ordering: designed (catalog) and built (binary:
      spin hint, `sched_yield`, sleep, OS wait), checked against each other.
- [x] Memory per lock and per thread (heap bytes at 1-64 threads; growth);
      state shared by every instance (static or `thread_local` data, found
      in the binary); allocation per acquisition (counted by the probe).
- [x] Known issues (lock bug audit, July 2026, plus what this phase found).
- [x] Linux x86-64 facts from the CXL host's compiler (see Next).

## Phase 2: fence correctness

A lock built from plain loads and stores needs a full fence in three
places: (1) between a write and the following read of other threads' state
(Dekker-style; every ISA); (2) at the end of `lock()`, so the critical
section's accesses cannot run before the read that granted entry (acquire);
(3) before the store that releases the lock in `unlock()`, so the critical
section's writes are visible first (release). x86 keeps (2) and (3) by
itself, so bugs there show only on weakly ordered CPUs: arm64 (this Mac),
not the CXL host.

- [x] **The benchmark no longer fences the critical section** (2026-11-23).
      It added two full fences per acquisition (after the breach check's
      write, and before `unlock()`), which supplied (2) and (3) for every
      lock. Now `workload.cs_fence` defaults to false; `--cs-fence` restores
      the fences to diagnose a failure. It is declared in titles, file names
      (`csfence`), run.json and the data metadata line; runs recorded earlier
      are titled as fenced. The breach check still catches `null` without
      its fence (3 of 3 runs).
- [x] **Fence-free sweep on arm64, every lock** (2026-11-23, this Mac, 0.3 s
      runs): 92 locks × 2 modes × 2/4/8 threads × 3 reps, then each failing
      lock × 2 modes × 3 thread counts × 5 reps fence-free and with
      `--cs-fence`. `--cs-fence` was redefined for this to put a full fence
      right after `lock()` and right before `unlock()` (in both modes), i.e.
      supply exactly the acquire and release a lock owes; a lock that then
      passes is missing fences, one that still fails has a protocol bug.
      Locks that fail fence-free (lock-level counts out of 15 runs):

      | Lock | Fence-free | With `--cs-fence` | Verdict |
      |---|---|---|---|
      | `bakery_nonatomic`, `boulangerie`, `dijkstra_nonatomic`, `lamport_sleeper`, `linear_cas_elevator_nca`, `hopscotch_local`, `yang_sleeper` | 15/15 lost updates | 0/15 | missing fences |
      | `linear_bl_elevator_nca`, `dijkstra_nonatomic_sleeper`, `tree_bl_elevator`, `linear_lamport_elevator_nca` | 11–14/15 | 0/15 | missing fences |
      | `tree_lamport_elevator`, `burns_lamport`, `halfnode`, `linear_lamport_elevator` | 3–8/15 | 0/15 | missing fences |
      | `linear_cas_elevator` | 0/15 (thread-level 2/15) | 0/15 | missing fences |
      | `net_elevator` | 1/10 at 4 threads, only with the machine loaded (passed the quiet sweep) | 0/10 | missing fences |
      | `linear_bl_elevator` | 8/15 | **4/15** | protocol bug (the Burns–Lamport waker handoff, see Phase 3) |
      | `hbo` | 0/15 (2/18 hangs in the first sweep) | 1/15 hang | hangs, cause unknown |
      | `null` | fails every run | — | expected |

      Every other lock passed every run, including all `std::atomic` ones
      (`bakery`, `dijkstra`, `knuth`, `peterson`, `szymanski`, `lamport`):
      the compiler's default ordering gives them acquire and release. Every
      lock the 2026-11-23 audit flagged for a missing fence failed.
- [x] **Oracle strength.** Positive control `unfenced_ticket` (registered,
      family control): a ticket lock whose handoff is plain loads and stores
      with no fences. On arm64, 0.3 s runs, 5 reps per cell: fence-free it
      loses updates in 15/15 lock-level runs (2, 4 and 8 threads) but only
      3/15 thread-level runs (all at 2 threads); with `--cs-fence` it passes
      30/30. So the old harness fences did hide this class of bug, and
      **lock-level mode is the oracle**; a thread-level pass proves little.
      Still worth adding: a multi-word record written in the critical section
      and checked by the next holder.
      The host x86-64 run on 2026-11-30 confirms the control passes there;
      see Findings. The arm64 run remains the positive-control validation.
- [ ] **Static review**: the three fence points per lock, recorded in the
      catalog, starting from the 2026-11-23 audit table in Findings.
- [x] **The min and grouped benchmarks no longer fence their critical
      sections** (2026-12-02, user): min's `Fence()` before `unlock()`
      (thread-level mode) and grouped's fence in the breach check are gone, with
      no option to restore them. Neither counts lost updates (min runs one
      thread; grouped has only the breach check), so the max benchmark's
      lock-level mode stays the oracle. Numbers in the progress log.
- [ ] Repeat the sweep on the CXL host (x86): only write→read bugs can show
      there. Run 2026-11-30, inconclusive: the control passed (Findings).

## Phase 3: consolidate the software locks

One authoritative implementation per algorithm, all written one way
(decided 2026-11-23, user): shared lock state is read and written with plain
loads and stores, which compile to `mov`/`str`; ordering comes only from
explicit fences; no atomic read-modify-write; no `std::atomic` operations, so
the compiler adds no instructions of its own (no `xchg`, `stlr`/`ldar` or
`mfence`). How a thread waits is a separate, pluggable part (Phase 4), not
another copy of the lock.

**Convention**

- Shared variables are `volatile`, word-sized and naturally aligned (no
  bitfields, nothing wider than a register), inside the lock's `ALLOCATE`
  region, so `placement = locks` can put them in CXL memory.
- One fence header: `Fence()` (with its ThreadSanitizer variant) and three
  named uses that expand to it: `Fence()` after a write that must precede a
  read, `AcquireFence()` at the end of `lock()`, `ReleaseFence()` before the
  releasing store. The names make the three-point rule visible and
  greppable. `FENCE()` in `cxl_utils.hpp` goes.
- Waiting goes through a policy: `template <class Wait = DefaultWait>`; a
  waiting loop is `while (cond) wait.pause();`, and a releasing store is
  followed by `wait.notify(address)` (a no-op for the spinning policies).
- Enforced, not just written down: the inventory's Checks fail when a
  software lock shows any atomic RMW on any platform or lacks a recorded
  fence point, and the Phase 2 fence-free sweep must pass on arm64.

**Per algorithm** (from the 2026-11-23 audit)

| Algorithm | Copies today | Authoritative version | Changes |
|---|---|---|---|
| Bakery | `bakery` (std::atomic), `bakery_nonatomic` (volatile, no release fence), `BnBakerySync` (balancer copy, every fence) | one class: `bakery_nonatomic`'s padded per-thread entries with `BnBakerySync`'s fences | `BnBakerySync` wraps it; `bakery_nonatomic` becomes an alias |
| Boulangerie | `boulangerie` | itself (a different algorithm) | release fence; `Fence()` for `FENCE()` |
| Dijkstra | `dijkstra` (std::atomic), `dijkstra_nonatomic`, `dijkstra_nonatomic_sleeper` (modified algorithm, semaphore) | `dijkstra_nonatomic` | release fence; the sleeper becomes Dijkstra with a blocking wait policy, original algorithm |
| Lamport fast mutex | `LamportLock` (`x`, `y` std::atomic), `lamport_sleeper` (volatile, fences missing, `malloc`) | `LamportLock` with plain `x`, `y` | acquire and release fences, `b[i]` before `x`; keeps the trylock that wakers and balancers use; sleeper = Lamport + wait policy |
| Knuth | `knuth`, `knuth_sleeper` (both std::atomic) | rewritten plain + fences | fence after each `control` store, acquire, release; sleeper = Knuth + wait policy |
| Filter (Peterson) | `peterson` (std::atomic) | rewritten plain + fences | fence after `last_to_enter`, acquire, release |
| Szymanski | `szymanski` (std::atomic in a `std::vector`, yields) | rewritten plain + fences | fence after each flag store, acquire, release; `ALLOCATE`; wait policy instead of `yield` |
| Yang–Anderson | `yang` (complete), `yang_sleeper` (pre-July, unconstructed semaphores) | `yang` | `ALLOCATE` instead of `malloc`; sleeper = Yang + wait policy |
| Burns–Lamport | `BurnsLamportMutex`, `BnWakerLock` (copy) | `BurnsLamportMutex` | release fence; `BnWakerLock` removed |
| Linear elevator | `linear_*_elevator`, `_nca` (two fewer fences) | one template; padded or packed layout as a parameter | acquire fence; fence between clearing the waker flag and releasing the waker lock |
| Tree elevator | `tree_*_elevator` (`val` std::atomic, flags volatile), `_nca` (flags std::atomic) | one template with a layout parameter | `val` and flags plain; acquire; release before the grant on every path |
| Network locks with software balancers | `bitonic_`/`periodic_` `bl`, `lamport`, `bakery` | balancers use the classes above | acquire fence on the non-waker path |
| Waiting filter, software balancers | `wf_bitonic_bl`, `_lamport`, `_bakery` (release/acquire atomics) | to decide: convert, or allow as a third style | — |

**Names.** Every registered name stays and maps to an authoritative class
plus a wait policy, so earlier data stays comparable. The `_nonatomic` and
`_sleeper` names become aliases (marked in the catalog) until the first host
baseline, then go (Phase 8). Wait variants get a suffix, e.g. `bakery@park`.

**Order of work**, one commit per algorithm, each with its inventory facts,
the Phase 2 sweep, and a same-session old/new comparison: fence header and
wait-policy interface; Burns–Lamport (used by the elevators and the network
locks); Lamport; bakery; Dijkstra; Knuth, Peterson, Szymanski; Yang; the
elevators; the network locks.

**Progress**

- [x] Fence header (`lock.hpp`): `Fence()`, `AcquireFence()`, `ReleaseFence()`,
      `StoreFence()`. On x86 only `Fence()` is an instruction (TSO keeps the
      other orders); on arm64 `dmb ish`, `dmb ishld`, `dmb ish`, `dmb ishst`.
      All have a `"memory"` clobber: **the old `Fence()` had none**, so the
      compiler could move ordinary (non-volatile) memory accesses, such as a
      real critical section's data, across it. `FENCE()` removed.
- [x] Wait policies (`wait_policy.hpp`): `lockwait::Spin`, `Hint`,
      `YieldEvery<K>` (`SpinThenYield` = K 1024), `Yield`; one object per
      wait, `notify()` for later blocking policies. Each lock defaults to the
      waiting it had.
- [x] Burns–Lamport: release fence; acquire/release-strength fences in
      `trylock()` (one locked instruction per attempt on x86 instead of
      three). Its three copies (`BnWakerLock` in the network locks, the wire-
      indexed lock's use of it, `net_elevator`'s `WakerLock`) replaced.
- [x] Lamport: `x`, `y` plain; `b[i]` before `x` (`StoreFence`), acquire,
      release, and the same in `trylock()` (which relied on `y`'s atomic store
      to publish `fast`). **Bug fixed:** `unlock()` after a waker's
      `trylock()` cleared `y`, which could release another thread's hold on
      the mutex and make two threads waker leader; it now releases only what
      the thread holds.
- [x] Bakery: one class (padded entries, 64-bit numbers, every fence);
      `bakery_nonatomic` is an alias; `BnBakerySync` uses it.
- [x] Boulangerie: release fence, acquire between `choosing` and `number`,
      64-bit numbers.
- [x] Dijkstra: one class (release fence added); `dijkstra` is an alias.
- [x] Knuth, Peterson (filter), Szymanski rewritten plain + fences;
      Szymanski's state moved into an `ALLOCATE` region.
- [x] Yang: state in `ALLOCATE` regions, `delete` for `new`, wait policy.
- [x] Linear and tree elevators: one template each, layout as a parameter;
      acquire at the end of `lock()`; tree: plain `val[]` and flags, release
      before every grant. `net_elevator`: acquire fence (it lost updates under
      load).
- [x] Network locks: acquire on the non-waker path; balancers rely on their
      locks' fences (two extra full fences per balancer removed).
- [x] The inventory enforces the rule: `rmw_free = true` on 29 locks (16 since the 2026-12-02 pruning); the
      Checks fail if any shows an atomic RMW or library synchronisation on
      any platform. x86-64 RMW-free count: 14 → 29 (equal to arm64).
- [x] **Fence-free sweep after consolidation** (arm64, 2026-11-23, every lock
      × 2 modes × 2/4/8 threads × 3 reps, failures rerun with `--cs-fence`):
      every consolidated lock passes every run, including
      `linear_bl_elevator` (its protocol bug was the waker handoff, fixed by
      Burns–Lamport's release fence) and `net_elevator`. Still failing, all
      outside this phase's changes: the sleepers (`dijkstra_nonatomic_sleeper`,
      `lamport_sleeper`, `yang_sleeper`: missing fences), `mcs_local` (4/18),
      `halfnode` (4/18) and `hopscotch_local` (10/18) (missing fences; on the
      decide-with-the-user list), hangs in `hbo` (3/18), `lw_periodic_bl`
      (1/18, the known `lw_*` residual) and `threadlocal_ticket` (1/18, the
      lost-wakeup window its source warns about), and the two controls.
- [x] **Same-session old/new throughput** (arm64, roof, thread-level, 29
      locks × 1/2/4/8 threads × 5 reps × 0.5 s, old and new interleaved):
      new/old geometric mean 1.00 (1 thread), 1.00 (2), 1.09 (4), 1.26 (8;
      includes old-binary collapses such as `periodic_bl`). `dijkstra`
      1.1–2.3× faster (its std::atomic acquire/release on every access are
      gone). Locks that gained fences pay a little at 2–4 threads:
      `linear_bl_elevator` −11%, `net_elevator` −14 to −21%, the former
      `_nonatomic` copies −3 to −13%; the network locks are 3–4% slower at
      1 thread. The old binary failed runs the new one passes
      (`linear_bl_elevator_nca` 14/15, `dijkstra_nonatomic` 4, `boulangerie`
      2). x86, where the removed `xchg`s should help, is measured on the host.
- [x] **Waiting filter** (`wf_*`, 2026-11-29, user's decision): plain loads
      and stores with fences like the other software locks. The successor
      spins on a plain load of the predecessor's phase bit, then
      `AcquireFence()`; unlock is `ReleaseFence()` and a plain store. Was
      release/acquire byte atomics. All eight `wf_*` pass fence-free (arm64,
      2/4/8 threads, both modes, 5 runs each). Old/new, same session, arm64:
      0.97–1.01× at 1 thread, 0.87–0.99× at 2 (`dmb` instead of
      `ldarb`/`stlrb`); 4 and 8 threads within noise (`ticket`, unchanged,
      read 1.19× at 8). On x86 both forms are plain `mov`s. `wf_periodic_*`
      still draw a global fetch-add ticket, so they are not RMW-free.
- [x] **Phase 1 fixes** (2026-11-29, user's decisions):
  - Cohort locks: keep the `FIXME(cohort)`/`TODO(cohort)` tags, which state
    the change each needs (handoff cap for `cohortTicket`, cohort handoff
    for `cohortTAS`, per-instance nodes for `cohortMCS`); not fixed now.
  - `exp_spin`: the back-off counter is per wait (a local in `lock()`,
    reset at each acquisition) instead of one static for the process;
    `TODO(label)` removed. Passes fence-free. At the roof it still hands the
    lock back to its last holder in ~100% of acquisitions, as before: that
    is test-and-set with back-off, not the counter.
  - Retired as redundant: `mcs_local`, `halfnode`, `hopscotch_local` (all
    three failed fence-free and shared state between instances). Sources,
    registry, catalog and sets updated; `HARDWARE_CXL_SET` takes `mcs`.
  - The commented-out `futex` include is removed, and `futex` retired
    (2026-11-29, user): source, registry, conditional-lock list, catalog.
  - `name()` matches the registered name for every lock except the four
    aliases, which are the same class as another name and report it
    (`bakery_nonatomic`, `dijkstra_nonatomic`, `lw_bitonic_bakery`,
    `lw_bitonic_cas`); the inventory no longer flags those. The elevator
    templates build their name from the waker lock and the layout.
  - Stale comments updated: `constants.py` on `yang`, `yang_sleeper` and
    `tree_bl_elevator_nca`; "MUST be singleton" in `mcs`, `mcs_nca` (stale:
    per-instance state) and in `clh`, `mcs_malloc`, `mcs_sleeper` (now says
    what is shared); README "Unsupported locks".
- [ ] Catalog: the three fence points per lock (Phase 2's static review).
- [ ] Trim full fences that a weaker one covers (Yang's nine, the network
      locks' waker path), measured on the host.
- [ ] **TODO: standardize lock allocation (user, 2026-12-04).** Every lock must
      allocate all of its state through `ALLOCATE` (so through the
      `LockStorageArena` when one is active), and nothing through `new`,
      `malloc` or a member container, so that the run configuration decides
      where all of it lives: `placement = "locks"` (`mbind` per region), the
      max benchmark's lock table (`workload.lock_count`) and the shim's
      co-located storage in Tigon. Found writing the Xeon 6 full suite
      (Findings, 2026-12-04, "Lock state outside `ALLOCATE`"). Allocations
      outside `ALLOCATE` today:
  - `yang_lock.cpp:50` `new YangMutexHelper()`; `yang_sleeper_lock.cpp` `malloc`
    (31-40) and `new YangSleeperMutexHelper` (47-48, 182);
  - `bitonic_networks.hpp`: `new Node[]` (191), `new Balancer[]` (340, 507),
    `new Merger` (345-346), `new BitonicNetwork` (430-431), `new Block` /
    `new Block*[]` (512-513, 613-615): `bitonic_bakery`, `periodic_cas`,
    `lw_periodic_cas`, `seq_bitonic_cas`, `wf_bitonic_cas`, `wf_bitonic_bakery`,
    `hb_bitonic_cas`;
  - `malloc` in `dijkstra_nonatomic_sleeper_lock.cpp:17-18`,
    `knuth_sleeper_lock.cpp:18-22`, `lamport_sleeper_lock.cpp:13-15` (the
    sleepers may instead go with Phase 4's replacement).
  Done when: those sites use `ALLOCATE` (one region per lock, or one per
  network level, laid out with `RegionLayout`); a test builds every lock
  under a Measure arena and a counting `operator new`/`malloc` hook and
  fails if `init()` allocates anywhere else (so a new lock cannot regress
  it); `MUTEX_BENCH_PLACEMENT=1` on the host reports each of them on the
  chosen node; and the network locks join the many-locks experiment. Ask
  the user before changing the lock code (it changes the network locks'
  layout, so their earlier data is from older code).
- Deferred to Phase 4 (pending): the sleeper variants
  (`dijkstra_nonatomic_sleeper`, `lamport_sleeper`, `knuth_sleeper`,
  `yang_sleeper`). Until then they keep their semaphores; three of them failed
  the fence-free check until their missing fences were added (2026-12-02).

- [x] **Base class** (2026-11-29, user's decision): `SoftwareMutex` carries
      no state. The `std::binary_semaphore` moved into the three locks that
      sleep on it (`wait_spin`, `lamport_sleeper`, `dijkstra_nonatomic_sleeper`,
      as a `SleepSlot`); the breach-check word, which every instance
      `malloc`'d and never freed, is the benchmarks' own `BreachCheck`
      (`lib/utils/breach_check.hpp`), on its own cache line. Every lock is 32
      B smaller per instance (`spin` 48 → 16 B; `wf_bitonic_bl` 10.1 → 8.3 KB
      at 32 threads). Old/new, same session, arm64: 0.95–1.10× at 1–8
      threads (noise), `spin` 1.06–1.10× at 2–8 threads (its breach word no
      longer shares a heap cache line with it, plausibly).
- [x] **Dead sources removed** (2026-11-29, user): `exp_ticket_lock.cpp`,
      `k42_lock.cpp`, `linear_lamport_elevator.cpp`, which nothing compiled.

### Tracked source notes

Known mismatches are marked in the lock sources with greppable tags
(`grep -rn 'TODO(rework)\|TODO(fix)\|TODO(topology)' lib/lock`). When a
lock is fixed, renamed or removed, delete its tag and update this table.

| Tag | Meaning | Where |
|---|---|---|
| `TODO(rework)` | kept, but needs modification before its results mean what its name says (user, 2026-12-02) | none left: `hmcs`, `hbo`, `cohortPTicket` got NUMA-node clusters and `ALLOCATE` memory 2026-12-04; `clh` and `hclh` were rewritten 2026-12-03 |
| `TODO(fix)` | known defect | `yang_sleeper`: semaphores never constructed, slots not zeroed, `release()` past the maximum, leaks in `destroy()` (left for Phase 4's replacement, user 2026-12-02) |
| `TODO(topology)` | hierarchical lock with a made-up topology | none left since 2026-12-04 (the `Now` choices of `lib/lock/variants/hierarchical.hpp` keep the old shape on purpose) |


## Phase 4: wait policies

`LOCK_ALIGNMENT_PLAN.md` (2026-12-03) covers the test-and-set part of W3: one spin lock
template (`lib/lock/variants/tas_family.hpp`, built), whose policies need two calls, `busy()`
and `lost()`. Waiting choices for `ticket` and `mcs` are variants there too, and its Mac screen
is the first data for this phase: `LockSpinWait`'s yield after 1024 hints costs FIFO locks
30-45% at 6-7 threads on 8 cores, never yielding collapses when threads outnumber cores, and
yielding after a fixed time did neither job on macOS (Findings, 2026-12-03).

**Planned, not started** (user, 2026-12-02): make waiting and sleeping a
generalized policy, so every lock can be compared under different waiting
dynamics, and use it to replace the sleeper locks. Earlier (user,
2026-11-29): the target environment is unlikely to support kernel waiting, so
`park` is for comparison here, not a default.

### Replacing the sleeper locks with wait policies (plan, 2026-12-02)

**Where the library stands** (survey of `lib/lock`, 46 locks):

| How the lock waits today | Locks |
|---|---|
| `Wait` template, calls `Wait::notify` | `bakery`, `boulangerie`, `burns_lamport`, `dijkstra`, `knuth`, `lamport`, `peterson`, `szymanski`, the linear and tree elevators |
| `Wait` template, no `notify` yet | `yang` |
| fixed spin-then-yield macro (`LockSpinWait` or the network and counting macros) | `mcs`, `clh`, `hopscotch`, `ticket`, `anderson`, `hclh`, `hmcs`, `cohortPTicket`, the network and counting locks |
| own retry loop on an atomic | `exp_spin`, `hard_spin`, `ttas`, `cxl_fast_exp`, `hbo` |
| own sleeping code: the locks to replace | `wait_spin`, `lamport_sleeper`, `dijkstra_nonatomic_sleeper` (one `SleepSlot` semaphore per lock), `knuth_sleeper` (a semaphore per thread, 50 us timed waits), `yang_sleeper` (a semaphore per thread) |

Each sleeper is a separate copy of an algorithm, so it misses fixes made to
the original (three of the five lost updates fence-free on arm64 until 2026-12-02), and it
answers only "this lock, sleeping one way".

**What must change in the interface.** `while (cond) w.pause();` does not tell
the policy what it is waiting for, so nothing can block on it. The wait needs
the address and the value last seen, `w.pause(addr, seen)`, and every store
that can end a wait needs `Wait::notify(addr)`. Spinning policies ignore both.

1. **W0, interface.** Extend `wait_policy.hpp` as above; add `notify` to
   `yang`; keep each lock's current waiting as its default, and check that its
   throughput does not move beyond the repetition spread.
2. **W1, policies.** The table below. `sleep-d` first: it needs no `notify`
   and no kernel wait queue. `park` needs 32-bit watched words and a lost
   wake-up argument per lock.
3. **W2, names.** Register chosen pairs as `<lock>~<policy>` (`@` is taken by
   Tigon's site paths), from one macro, so a policy costs no copy of a lock and
   no run-time branch in the wait loop. A plain name keeps the default.
4. **W3, convert the rest.** Handoff locks next (one watched word each):
   `ticket`, `mcs`, `hopscotch`, `anderson`, `clh`; then the network and
   counting locks; then the test-and-set locks, where the policy is the
   back-off. The hierarchical locks wait for their rework.
5. **W4, screen and compare.** Stage W1 below, then every converted lock x the
   chosen policies on the Stage A workloads, at 1-24 threads and, separately,
   at 32, 48 and 72, where waiting policy should matter most.
6. **W5, remove the sleepers.** One at a time, when its replacement passes the
   lock-level correctness runs on arm64 (fence-free) and x86, has no hang in
   the Stage A grid, and is not slower than the sleeper beyond noise at any
   thread count, or the user accepts the difference:

| Sleeper | Replaced by |
|---|---|
| `wait_spin` | test-and-set (`hard_spin`'s loop) ~ `park`, and ~ `sleep-d` |
| `lamport_sleeper` | `lamport` ~ `park`, `sleep-d` |
| `dijkstra_nonatomic_sleeper` | `dijkstra` ~ `park`, `sleep-d` |
| `knuth_sleeper` | `knuth` ~ `sleep-d` (it is a 50 us poll today) |
| `yang_sleeper` | `yang` ~ `park`, `sleep-d` |
| `mcs_sleeper` (removed 2026-12-02 as a shared-state copy) | `mcs` ~ `park` |

   Then delete `sleep_slot.hpp` and `SLEEPER_SET`.

**Open for the user:** whether `park` (kernel waiting) is worth building given
the target environment, or `sleep-d` and `monitor` are enough; and whether
policies may use atomic read-modify-write for the hardware locks (the software
locks may not).

The fastest way to wait that still obeys the rule (no RMW on the lock's
memory), chosen per regime from measurements; it becomes the software locks'
default `Wait`.

| Policy | How a waiter waits | RMW-free | Notes |
|---|---|---|---|
| `spin` | re-reads only | yes | today's bakery, Peterson, Knuth, Dijkstra, Lamport |
| `pause` | spin hint every iteration (`pause` / `yield` instruction) | yes | |
| `yield-K` | spin hint; `sched_yield()` every K spins, K = 1, 64, 1024 | yes | K = 1024 is today's `LockSpinWait`; K = 1 is `spin`'s and Szymanski's |
| `backoff` | exponential busy back-off, counter local to this wait, capped, then yield | yes | what `exp_spin` meant to do |
| `sleep-d` | spin K, then `nanosleep(d)`, d = 1, 10, 100 µs | yes | Linux rounds short sleeps up to the timer slack (50 µs by default; settable per thread) |
| `park` | spin K, then block in the kernel on the watched word (Linux futex, macOS `os_sync_wait_on_address`); the releaser wakes only when a park flag is set, flag and check ordered by fences on both sides | yes in user space: the kernel only compares the word | needs 32-bit watched words; locks that wait on other threads' variables (bakery's scan) need a park flag per variable; cannot wake across hosts sharing CXL memory |
| `monitor` | hardware wait on the cache line: x86 `UMONITOR`/`UMWAIT` (WAITPKG; check the host CPU), arm64 `WFE` armed by an exclusive load | `UMWAIT` yes; arm64's `LDXR` is an exclusive load with no store: decide whether the rule allows it | |

Excluded: `std::binary_semaphore`, `std::mutex`, condition variables and
`std::atomic::wait`, whose user-space counters use RMW.

- [ ] **Stage W1, screen.** Four algorithms covering the ways a lock waits:
      own-flag handoff (`linear_bl_elevator`), scanning other threads
      (`bakery`), turn variables (`lamport`), a tree (`yang`); × about 12
      policy settings × threads 2, half the cores, all cores, 1.5× and 2× the
      cores × roof, cs 200 ns / ncs 1 µs, cs 2 µs / ncs 10 µs; pinned
      compact, fence-free, 3 reps, locks interleaved. On the CXL host, then
      on this Mac for arm64; about 2 h per platform.
- [ ] **Metrics:** throughput; CPU time per acquisition (`capture = rusage`;
      spinning burns cores that blocking frees); context switches; fairness
      (the starvation seen 2026-11-20 past 8 threads came from wait policy);
      acquire-latency p50/p99/p99.9 (latency capture), since blocking adds
      wake-up time.
- [ ] **Choice:** per regime, the fastest policy within noise (overlapping
      bootstrap CIs are ties), ties broken by CPU per acquisition, rejecting
      any policy that collapses fairness. One default for all software locks
      if it is within 5% of each lock's best; otherwise a per-lock default in
      the catalog. To test, not assume: a spin hint wins with at most one
      thread per core, parking (spin K, then block, with K near the cost of a
      context switch) above that.
- [ ] **Stage W2:** every software lock × the top three policies, inside
      Phase 6's grid.

Prerequisites: Phase 2 (fences correct) and Phase 3's wait-policy interface;
W1 can start once its four algorithms are consolidated.

## Phase 5: correctness check on the target host

- [ ] Short repeated runs with the breach and counter checks at every thread
      count used later, fence-free. Failing or hanging locks are excluded
      from rankings and listed with the failing condition (expect `lw_*`,
      about 1–3% hangs).

## Phase 6: measurements

Linux CXL server, DRAM first. Record and fix: governor, turbo, SMT, idle
machine, `lscpu`.

Factors: threads (1, 2, 4, … one socket's physical cores, all physical
cores; SMT and oversubscription at 1.5× and 2× cores as separate regimes);
pinning (compact, scatter); contention grid critical 0 / 200 ns / 2 µs ×
non-critical 0 / 1 µs / 10 µs (0 × 0 is the roof); later memory placement and
CXL latency.

Metrics: throughput; Jain's index; slowest-thread share; reacquire share;
CPU time and context switches; acquire-latency percentiles (shortlist only).

Noise control: 3 s measured plus warmup; 5+ repetitions (3 in stage A);
locks interleaved within each repetition; ticket throughout as a drift
reference; medians with bootstrap 95% confidence intervals.

| Stage | Locks | Grid | Time | Status |
|---|---|---|---|---|
| A: screen | all eligible: 41 since the pruning (83 in the data so far; `lock_characterization.toml` header lists the ones left out) | 3 workloads (roof; 200 ns CS with 1 µs or 10 µs between) × threads 1, 2, 4, 8, 12, 16, 24, 32, 48, 72 × compact × 3 reps of 3 s, × lock memory in DRAM or on CXL (placement = locks) | ~3.6 h per environment | done on the pruned library (42 locks, both environments): second full run 2026-12-03, usable at 1-32 threads (Findings); the first full run and the pre-pruning CXL run are superseded |
| Xeon 6 full | all 42 (roof), 25 focus, 12-13 for shared lines and many locks, Tigon: 3 to 26 | `experiments/suites/xeon6_full.toml`: roof to 256 threads (compact, scatter) on nodes 0/1/2; contention, critical-section length, shared lines, many locks (K = 16 to 16M); Tigon scenarios, lock zoo, contended payment, database size on node 0/1/2 and interleaved 0+2 × 3 reps | ~14.4 h plus builds and loads | written 2026-12-04, not run |
| B: focus | ~25: one per group from A, outliers, disputed | 6 contention points × 10 thread counts × 2 pinnings × 5 reps | ~15 h | not started |
| C: CXL | ~10 | 2 contention levels × 8 thread counts × DRAM / CXL process at 3 latencies / CXL locks only × 5 reps | ~4 h | not started |
| D: Tigon sites | the `tigon` set + `uninjected` | `experiments/suites/tigon_sites.toml`: YCSB (uniform, Zipf 0.99) and TPC-C (1 and 1/4 partition per worker) × lock at the latch site, the B+-tree site, both, none × 4–32 threads × 3 reps | ~4.7 h | superseded by `tigon_cxl.toml`, complete 2026-11-30 (36/36 runs) and analysed (Findings); `tigon_sites.toml` itself not run on the host |
| D3: co-located locks | `exp_spin` (inline, direct, colocated); `ticket`, `system`, `mcs`, `bakery` (direct, colocated); both references | `experiments/suites/shim_colocated.toml`: ycsb-uniform, ycsb-hot, Payment, NewOrder (CXL only, to 32) at the latch × CXL 4, 18, 32, 46 / DRAM 4 × 3 reps | ~2 h | screen (1 rep × 2 s, threads 4–44 step 5) run 2026-12-02 and analysed (Findings) |
| D2: shim paths | `spin`, `exp_spin` (inline, direct, wrapper); `ticket`, `mcs`, `bakery`, `system` (direct, wrapper); both references | `experiments/suites/shim_paths.toml`: ycsb-uniform, ycsb-hot, Payment at the latch, ycsb-index at the B+-tree, NewOrder at both (CXL only) × DRAM/CXL × 4, 18, 32, 46 threads × 3 reps | ~3 h | screen (1 rep × 2 s, 34 min) run 2026-12-02 UTC and analysed (Findings); full run optional |

Stage D measures the locks inside an application, at each place Tigon's
synchronization can be replaced (README, "Tigon lock sites"): the record
latch and the B+-tree node latch, one at a time and together, against Tigon
uninjected. Each point's run.json entry has the shim's counters per site
(latches claimed, acquisitions, acquisitions that found the lock held).

## Phase 7: analysis

- [ ] Per-lock profile: single-thread cost, cost per handoff at saturation,
      scaling shape, fairness, CPU burned, oversubscription collapse point,
      pinning sensitivity.
- [ ] Groups from the data: feature vectors (log throughput relative to the
      median lock at each point, plus fairness), clustering, 2-D projection;
      compared with Phase 1 families (contingency table, adjusted Rand
      index). Every lock outside its family is a finding to explain.
- [ ] Rankings per regime with confidence intervals; overlaps reported as ties.
- [ ] Outliers on the shortlist explained with hardware counters.
- [ ] A new `python -m scripts` command over a suite folder: CSV, figures, and
      a summary map (single-thread cost vs handoff cost at saturation,
      coloured by family, marked by fairness). First version 2026-12-02:
      `python -m scripts characterize` (`scripts/characterize.py`): per-lock
      profiles, scores relative to the median lock, champions per family and
      regime with ties judged by repetition spread (not yet bootstrap
      intervals), average-linkage behaviour groups with the adjusted Rand
      index against family, ordering and wait policy, the summary map and a
      score heatmap. Tested on synthetic data and on a small container run.

## Phase 8: act on the results

- [ ] Rebuild the sets in `constants.py`: series by design, comparison sets by
      measured behaviour.
- [ ] **TODO: the seven usable locks in no set.** Run and characterize them
      first, then decide with the user which sets they join (user, 2026-12-02).
      Not added to any set until then.
  - [x] `anderson`: in `CHAMPIONS_SET` since 2026-12-03 (user; ticket champion of the
        second full Stage A run).
  - [ ] `ttas` (the eighth, added 2026-12-03): in the Stage A suite, in no set.
  - [x] `hmcs`: in `CHAMPIONS_SET` since 2026-12-03 (user), chosen with made-up clusters;
        NUMA-node clusters and `ALLOCATE` memory since 2026-12-04, not characterized since.
  - [ ] `cohortPTicket`: NUMA-node cohorts and `ALLOCATE` memory since 2026-12-04, not
        characterized since.
  - [ ] `hbo`: hang fixed 2026-12-02; NUMA-node clusters since 2026-12-04, so all its
        earlier data is from older code.
  - [ ] `knuth_sleeper`: collapsed in both 2026-12-02 runs.
  - [ ] `yang_sleeper`: fences fixed 2026-12-02; hung at 32 threads before that;
        semaphores never constructed.
  - [ ] `umwait`: not in the Stage A suite; needs an Intel host with WAITPKG
        (the CXL host is AMD) and the compiler define `inc_umwait`
        (`scripts/builder.py`).
  The first six run in the full Stage A (`lock_characterization.toml`); then
  `characterize --save-groups` and `inventory --table-only`.
- [x] Remove the alias names left by Phase 3 and the Phase 1 aliases (2026-12-02, with the pruning).
- [ ] Update the champion tables in the two docs.

## Claims to confirm or retire

| Claim | Source | Test | Result |
|---|---|---|---|
| RMW-freedom is essentially free | `ELEVATOR_SET_COMPARISON.md` §7.8 point 1 | Pairs differing only in primitive (`linear_bl_elevator` vs `linear_cas_elevator`, `wf_bitonic_bakery` vs `wf_bitonic_cas`), within and across sockets | partly (Stage A, one socket): holds for the elevators up to 24 threads (`linear_bl`/`linear_cas` 0.93-1.24 on CXL roof, 0.98-1.48 on DRAM roof, 0.97-1.22 contended; `tree_bl`/`tree_cas` 0.93-1.17 roof, 0.89-1.12 contended); not for the waiting filter on roof (`wf_bitonic_bakery`/`_cas` 0.71 on CXL and 0.65 in DRAM at 8 threads), 0.39 in DRAM at 12 threads; about even on contended and light up to 32 threads (0.86-1.09) |
| Families separate by regime; the 12–16 thread inversion | §7.8 points 2–3 | Oversubscription regime with wait policy recorded; pairs differing only in wait policy | open |
| Network-shaped fair locks beat ticket 1.5–1.9× at saturation | `COUNTING_LOCKS.md` §3 point 2 | Saturated FIFO regime, pinned | partly (Stage A, CXL, 8-48 threads): `wf_bitonic_cas` beats `ticket` 1.3-1.8x contended and 1.9-3.2x on roof; `seq_bitonic_cas`, `lw_periodic_cas`, `periodic_cas` and `bitonic_bakery` are 0.8-1.3x contended, so it is the waiting filter, not the network shape |
| Designs F and G do not separate from B | `COUNTING_LOCKS.md` §3 point 4 | Oversubscription regime | contradicted for G at 8-24 threads (Stage A, CXL): `hb_bitonic_cas`/`seq_bitonic_cas` 0.66-0.98. F (`bo_*`) was removed |
| One champion per series | `CHAMPIONS_SET` comment | Per-series ranks with CIs, per regime | partly: rebuilt 2026-12-03 from Stage A (one host, one socket), ties judged by repetition spread, not intervals |
| Hierarchical locks win across sockets | design intent | After the topology fix, scatter pinning | blocked (topology TODO) |
| `software_cxl` is RMW-free | `constants.py` | Phase 1 disassembly | arm64: 11/11 yes. x86-64 (Apple clang): 5/11 in November; `lamport`, `peterson`, `knuth`, `linear_lamport_elevator`, `tree_bl_elevator`, `tree_lamport_elevator` compiled seq_cst stores to `xchg`. **Confirmed since Phase 3: 11/11 on arm64, x86-64 macOS and the Linux host's facts (2026-11-30)** |

## Decisions log

- **2026-11-20 (user):** plan approved. Phase 0 approved with these notes:
  keep the max benchmark's roof clean and separate; delays must be visible
  in the run title; pin and record assigned cores; hierarchical topology
  fixes are TODOs for now (no environment to test them); warmup for every
  run; track correctness and fairness and plot fairness for every run;
  update the config keys; do a second pass to check behaviour is consistent.
- **2026-11-20:** target host for Phases 2–3 is the Linux CXL server
  (recommended; `lscpu` still needed to set thread counts). Wait policy is
  measured as implemented and recorded per lock, not unified.
- **2026-11-23 (user):** commit Phase 0 (done: `5031da6`, not pushed);
  proceed with Phase 1.
- **2026-11-23:** the inventory is generated, not hand-written: facts that
  depend on the compiler come from the binary and are saved per platform,
  so the CXL host adds its own column instead of the table being rewritten.
  Problems found in Phase 1 are recorded, not fixed; fixes wait for Phase 5
  and the user's call.
- **2026-11-23 (user):** mark implementations that do not match their name
  (`TODO(label)`) and incomplete cohort locks (`FIXME(cohort)` with a
  `TODO(cohort)` fix) in the source, to keep track of them.
- **2026-11-23 (user):** the authoritative way to write a software lock is
  plain loads and stores (compiled to `mov`/`str`) backed by explicit fences:
  no atomic RMW, no `std::atomic` loads and stores, nothing the compiler adds.
  Consolidate the redundant implementations to that; find the most
  performant wait (back-off) that obeys the same rule; make sure the fences
  are correct, and remove the benchmark's critical-section fence so faulty
  locks show.
- **2026-11-23:** phases renumbered to put that work before the host
  measurements: new Phase 2 fence correctness, 3 consolidation, 4 wait
  policies; the old Phases 2–5 are now 5–8 (entries above use the old
  numbers). The benchmark's critical-section fences are off by default and
  kept behind `cs_fence` / `--cs-fence` only to diagnose failures.
- **2026-11-28 (user):** for Tigon, fix the shim settings: size locks for the
  run's threads (not 128), no shim fences for locks verified fence-free,
  claim latches before the measured window, record the shim's counters in
  run.json. Inject the B+-tree's node latches too, and be able to evaluate
  the B+-tree and the record-latch injection separately and together.
- **2026-11-28:** how (Findings, "Tigon lock sites"): Tigon chooses its sites
  at start (`TIGON_LOCK_SITES`) and registers each site mutex with the shim
  (`mutex_shim_register`, `MUTEX_SHIM_SCOPE=registered`), which claims it on
  creation; B+-tree readers stay optimistic, writers and waiters go through
  the lock; `uninjected` is the no-shim baseline; locks whose instances
  share state are left out of Tigon runs, from the inventory facts.
- **2026-11-29 (user):** finish Phase 3 before Phase 4. Phase 1 fixes:
  cohort locks keep TODO tags naming the needed change; `exp_spin`'s
  back-off per thread; no `hopscotch_local`; remove the commented-out
  `futex` include; `name()` strings match the registered names; stale
  comments match the code. Retire `mcs_local`, `halfnode`,
  `hopscotch_local` (redundant). `wf_*`: plain loads and stores with
  fences, like the other software locks. Phase 4 pending: sleeping needs
  deeper study, and kernel waiting is unlikely in the target environment.
- **2026-11-30 (user):** authorize only the narrow initialization fix for
  `LamportSleeperLock`; keep inventory corrections limited to analyzer/catalog
  tooling; retain `tigon_cxl.toml`'s 46-thread sweep (`stop = 47`). Do not
  change the shim or Tigon patches.
- **2026-11-30 (user):** keep the x86 fence sweep informational and
  inconclusive, without a `linux-x86_64` check entry, and continue to step 5.
- **2026-12-02 (user), pruning the library:** remove the aliases, the
  shared-state copies and the locks that do not match their description;
  keep `clh` with a note that it needs rework; keep `burns_lamport`
  (historical, and its try is used); keep `cpp_std`, remove `system`. Keep the
  elevator suite but only the control `_nca` variant; network and counting
  locks as proposed; keep `boulangerie`. Keep the hierarchical locks, marked as
  needing modification. Remove `net_elevator`. Rename `ring_ticket` after its
  origin (Anderson's array lock) with a TODO to fix it. Keep the classic
  locks even if slow, and `cxl_fast_exp`. The sleepers stay until a
  generalized wait policy replaces them: plan that first (Phase 4), so every
  lock can be compared under different waiting and sleeping dynamics.
- **2026-12-02 (user):** before implementing the native try, characterize
  every lock on the CXL host with the max workload: each lock's behaviour,
  the common sets and patterns across designs, and an updated champions set
  (the best lock of each technique). Done as Stage A
  (`experiments/suites/lock_characterization.toml`) plus a first version of
  Phase 7's analysis command (`python -m scripts characterize`); the user
  runs the suite on the host.
- **2026-12-02 (user, after the `shim_colocated` screen):** `auto` co-locates
  the locks that do not fit inline (done: a bare lock name is inline where it
  fits, colocated otherwise, direct for mutexes registered without storage).
  Asked for a proposal on a native try for every lock, with a per-lock audit,
  and for the MCS and bakery layout techniques: written as a Claude Doc,
  "Native trylock for injected locks: per-lock audit and proposal"
  (https://claude.ai/artifact/CETzrkyYCSEfHqJYnhNeQq). Awaiting the user's
  decisions there before any lock change.
- **2026-12-01 (user, after the `shim_paths` screen):** fix the wrapper's
  try (the nested-holder deadlock); make the direct path the default; go
  ahead with step C. Then, on the default: "if a lock is small enough for
  an inline injection it should be injected as an inline lock", so the
  default stays `auto` (inline where the lock fits, direct for every other
  lock; the wrapper only when named). Done: the wrapper's try claims the
  owner with a compare-and-swap; step C is the `colocated` site path
  (shim, `lib/utils/lock_storage.hpp`, Tigon patch 0004), validated by
  `experiments/suites/shim_colocated.toml`. Step C changes ALLOCATE/FREE
  (now functions that consult the shim's arena) and bench_utils' lock table
  (each entry can build its lock at an address); no lock's own code changed.
- **2026-12-01 (user):** the primary goal is to minimize the cost of
  injection. Implement steps A (a direct path for registered mutexes) and B
  (locks built inside the mutex) in the shim, with an experiment to validate
  them that the user runs on the host and relays back; then step C
  (co-located lock storage) and its test; after that, explore TwoPL changes
  (waiting instead of NO_WAIT). A and B may change the shim and, where B
  needs it, the lock library (done: `exp_spin` got a `trylock()`).
- **2026-11-30 (user):** run the DRAM environment of `tigon_cxl.toml` only up
  to the thread count that fits node 0, per workload family, and leave CXL's
  sweep as it is. Not chosen: one common cap, spilling DRAM onto the CXL
  node, or a smaller workload in DRAM. Implemented as a new suite key,
  `sweep_max`, which lowers one experiment's sweep `stop` in the named
  environments only (`scripts/suite.py`, README, `tests/test_suite.py`); the
  lock code, shim and Tigon patches are unchanged.
- **2026-12-02 (user):** apply the category review's changes (Findings,
  "Category review"); `CHAMPIONS_SET` waits for the full Stage A run.
- **2026-12-02 (user):** the seven usable locks in no set are not added yet:
  run and characterize them first (TODO in Phase 8).
- **2026-12-02 (user):** no benchmark fences its critical section: remove the
  fences left in min and grouped. (Not asked of the user: the max
  benchmark's `cs_fence` / `--cs-fence` was left in, off by default, as the
  diagnostic that tells a missing fence from a protocol bug.)
- **2026-12-02 (user):** add the missing fences to the sleeper locks now, rather
  than leave them failing until Phase 4; investigate `hbo`'s hang.
- **2026-12-02 (user):** apply the `hbo` fix. Leave `yang_sleeper`'s remaining
  defects for Phase 4, which replaces it; describe the fix in a TODO in its file.
- **2026-12-03 (user):** fix `clh`, `hclh` and `anderson` from the reference
  implementations in `LOCK_LIBRARY_COMPARISON.md`, and add a test-and-test-and-set
  spin lock. (My choices: LiTL's plain TTAS, with no back-off and no yield, under the
  name `ttas`; it joins no set until it is characterized, as decided for the other
  locks on 2026-12-02; `hclh`'s cluster is the thread id / 8, with the topology still TODO.)
- **2026-12-03 (user):** the adoption rule of `LOCK_ALIGNMENT_PLAN.md` stands (its section 2; a tie
  keeps our code). Build the preparation, the reference ports and the variants; iterate on the Mac;
  **one** large DRAM and CXL suite on the host at the end as the double check. Build
  `mcs+localnodes` and document it well. Try L3 caches as the clusters of the hierarchical locks. Write
  concurrent-locking's variants from the papers. (My reading: the separate new locks, section 7
  question 5, were not answered and are not built. My choices: 2 s instead of 3 s per execution, `roof`
  left out of the host suite, 72 threads added, and the time-based yield variants.)
- **2026-12-03 (user):** `CHAMPIONS_SET` rebuilt from the second full Stage A run (Findings):
  `exp_spin`, `anderson`, `mcs`, `hmcs`, `linear_bl_elevator`, `yang`, `periodic_cas`,
  `bitonic_bakery`, and the three new designs as before. `hclh` and `tree_lamport_elevator`
  dropped. (My choices within the user's "I like those selected champions": `mcs`
  stays over `clh`, a tie; `bitonic_bakery` stays as the RMW-free network; `yang` added, which
  the proposal left to the user.)

- **2026-12-03 (user):** on the second host, leave out the `+l3` variants; test the
  cohort locks as they were designed, on the machine's real NUMA structure. (Done
  2026-12-04, next entry.)
- **2026-12-04 (user: "change the cohort locks to use the real NUMA node"):** `hmcs`,
  `hclh`, `cohortPTicket` and `hbo` take as cluster the NUMA node (with CPUs) a thread
  runs on at its first `lock()`, from `lib/lock/cluster_map.hpp` (moved from
  `variants/`, which gained the NUMA kind). With it (mine, within the same request): their
  state moved into one `ALLOCATE` region each, the screened `+region` layout, because
  `placement = "locks"` missed it and the alignment plan exempts that change from the speed
  rule; `hmcs` became two levels (node, root) with its leaf threshold kept at 8; `cohortPTicket`
  has a grant slot per cohort at least. Their acquire and release steps are unchanged.
  The two LiTL ports take NUMA nodes too. Older results under these four names are the
  made-up clusters'. Checked on this Mac: two instances at once and the fence-free check
  (lock- and thread-level, 2/4/8 threads, one cluster and clusters of 2 thread ids via
  `MUTEX_BENCH_CLUSTER_SIZE`), address and undefined-behaviour sanitizers; all pass.
- **2026-12-04 (user: "Add the cs lines"):** `workload.cs_lines = K` (`--cs-lines`): the max
  benchmark's critical section writes one word in each of K 64-byte lines, in lock memory,
  and checks each against the completed critical sections. It is added work, named
  `linesK`. Pinning for min was not added (my recommendation: little to learn).

## Findings

- **2026-12-04, lock state outside `ALLOCATE` (found writing the full suite).** `yang` and
  `yang_sleeper` (`new YangMutexHelper`), the counting-network locks (`bitonic_bakery`,
  `periodic_cas`, `lw_periodic_cas`, `seq_bitonic_cas`, `wf_bitonic_cas`, `wf_bitonic_bakery`,
  `hb_bitonic_cas`: `new Balancer[]`, `new Merger`, `new Block`, `new Node[]`) and the three
  `malloc` sleepers (`dijkstra_nonatomic_sleeper`, `knuth_sleeper`, `lamport_sleeper`) keep part
  of their state in ordinary heap memory. So `placement = "locks"` never put that part on the
  chosen node: every node 1 / node 2 (CXL) result for these locks, in the smoke suite and in
  Stage A's CXL environment, is partly a DRAM result, and the smoke suite's `PLACEMENT` check
  could not see it (it reports `ALLOCATE` regions only). `placement = "process"` (all Tigon
  runs) placed everything. The many-locks experiment leaves these locks out, since their state
  would sit outside the table. TODO in Phase 3 ("Standardize lock allocation", user).
- **2026-12-04, Xeon 6 smoke suite (`experiments/suites/xeon6_smoke.toml`).** Host `x6787pT`, commit
  `1a78fd5` (clean), 29/29 runs complete, every point written (1300 lock points, 122 Tigon), 41 min.
  Clock not set: governor `powersave`, turbo on, in every run. Data in `data/xeon6_smoke`.
  - *Checks:* 8496 `PLACEMENT` reports, each on its run's node (0, 1 or 2), none with a page
    elsewhere; no thread left its pinned CPU or node. Repeat noise: `node2/shared-lines16` against
    the preflight, run/run ratio std 7-14% by thread count (single points to 0.79 and 1.65), so
    single-run differences under ~15% are noise.
  - *One thread:* the node makes no difference (42-88 ns a lock/unlock in `max`, 3-60 ns in `min`;
    the lines stay in the core's cache). `hb_bitonic_cas` costs 817 ns alone: `unlock()` spins 64
    times for a successor (`HANDOFF_SPINS`), and x86 `pause` is slow.
  - *Where the memory is matters, not whether the threads share a node.* 2 threads, CPUs 0+1 (node
    0) vs 0+43: with the lock on node 0 the split pair is slower (0.51-1.00, most handoff locks
    0.8-0.98); with the lock on node 1 it is faster for every lock (1.13-1.61), because one of its
    threads is then local. On CXL the ratio is mixed (0.70-1.56).
  - *CXL costs a single lock nothing.* Roof, contended (200/1000 ns) and 16 shared lines agree within
    noise on nodes 0, 1 and 2 at 42-168 threads (shared lines node 2 / node 0: 0.93-1.03 for every
    queue lock): the lines move between caches and are never read from memory.
  - *The hierarchical locks never beat `mcs`.* 42 threads split over the nodes: roof `hmcs`
    2.45-2.84, `hclh` 2.41-2.56 vs `mcs` 3.12-3.15 Mops/s; contended `hmcs` 1.43-1.55 vs `mcs`
    1.66-1.83; shared lines a tie. `cohortPTicket` is the one that gains from two nodes (1.27-1.50
    split vs 0.80-0.96 on one node: two local ticket queues share the spinners) but stays at half
    of `mcs`. With the cost set by the memory's node, keeping the lock inside a node saves nothing
    here, and the second level costs.
  - *Leaders:* `anderson` and `mcs` lead roof and contended at every count, 168 (SMT) included
    (roof 3.35-3.50); `wf_bitonic_cas` tracks them (2.9 at 168), `wf_bitonic_bakery` drops at 168
    (1.4-1.9). `hbo` gives 18-23 Mops/s at 2 and 43 threads by re-acquiring, 0.9 at 168, 0.5
    contended.
  - *Unfair:* `cxl_fast_exp` starves threads in 7 points (up to 72 of 86 with no acquisition, Jain
    0.01); `lamport` Jain < 0.8 in 29 of 48 points (down to 0.02); `exp_spin` in 6, `hbo` in 2.
  - *Tigon, all memory on CXL (node 2) vs node 0.* 8 threads 1.1-2.6x slower; 40 threads 4-18x
    slower, and YCSB uniform, cross and index fall from 8 to 40 threads (242k to 113k, 211k to 75k,
    1.04M to 365k commits/s) while TPC-C payment and YCSB hot still grow. RSS at most 2.4 GB of the
    8. Latches are almost never contended (at most 0.23% of acquisitions), so the lock changes Tigon
    by under 5% on DRAM; on CXL `ticket` is 12-22% under the baseline in 5 of 9 points and
    `exp_spin` matches it: a cold lock's acquire cost shows on CXL. `ycsb-index` node 2, 40 threads:
    the baseline's optimistic B+-tree restarts 0.45 times a commit (0.10 for the others) yet commits
    as many; `uninjected` 575k vs 365k for the rest (one run). Large locks, node 0, 84 threads
    (separate run): `mcs` 2.92M, `linear_bl_elevator` 2.45M, `bakery` 2.05M; RSS 30 GB.

- **2026-12-04, Xeon 6 preflight (`node2/shared-lines16-pin-scatter`).** Host `x6787pT`, commit
  `1a78fd5` (clean), 25 locks x 2/42/86 threads, 16 shared lines in the critical section, lock state
  and lines placed on node 2 (CXL), `scatter` pinning; governor `powersave` and turbo on (the clock
  step came after). Data in `data/shared-lines16-pin-scatter`.
  - *Checks, all passed:* 75/75 points, no error or lost update; 553 `PLACEMENT` reports, every page
    on node 2 (`other_pages=0`), and the reports include `HMCS_lock.cpp`, `HCLH_lock.cpp`,
    `cohortPTicket_lock.cpp`, `hbo_lock.cpp` and the shared lines (1088 bytes); every thread stayed
    on its pinned CPU and its node, split exactly in half between nodes 0 and 1. The four locks'
    region sizes match two clusters (`hmcs` 576/3136/5952 bytes at 2/42/86 threads; one cluster
    would be 448 at 2), so the host's nodes were read.
  - *FIFO locks are bound by moving the lines:* `mcs`, `anderson`, `hclh`, `hmcs`, `wf_bitonic_*`,
    the linear elevators all give 1.9-2.1 Mops/s at 2 threads and 1.7-1.95 at 86 (about 500 ns a
    hand-off).
  - *The cohort locks gain nothing here:* `hmcs` 1.91 and `hclh` 1.93 vs `mcs` 1.95 at 42 threads;
    `cohortPTicket` 1.23 (near `ticket`, 1.08). At 2 threads every hand-off crosses nodes and costs
    the same as at 42, where `hmcs` keeps most hand-offs inside a node, so with the lines on CXL a
    hand-off inside a node is not cheaper. Untested guess: on one socket a CXL line's home is set by
    its address, not by the half the threads run on. The node 0 runs and `roof` compact vs scatter at
    2 threads (CPUs 0,1 vs 0,43) in the full smoke suite test it.
  - *Re-acquiring locks keep the lines in one cache:* at 2 threads `hbo` 19.0, `exp_spin` 8.7,
    `cpp_std` 7.7, `lamport` 7.5, `cxl_fast_exp` 7.1 Mops/s, 92-100% re-acquisitions. At 42 and 86
    `hbo` leads (2.73 and 1.71; 99% re-acquisitions, Jain 0.88/0.78) and at 86 gives node 0 68% of
    acquisitions (its node preference); `lamport` 2.31/2.76 but Jain 0.55/0.59.
  - *Starvation and collapse:* `cxl_fast_exp` at 86 threads, 62 threads (all 43 of node 1's) got no
    acquisition in the 1 s run, Jain 0.02; `exp_spin` 0.37 then 0.16; `peterson` 0.21/0.14; `knuth`
    0.87/0.61.

- **2026-12-02, `hclh` is not the HCLH lock, and its threshold is never
  reached** (found by reading, while comparing with libslock; nothing run).
  Each waiter spins on its own node behind a `next` pointer, level by level:
  the HMCS shape with HCLH field names. libslock's `src/hclh.c` is the real
  algorithm (local queue spliced into a global one, spinning on the
  predecessor). The hand-off test compares `cluster_id` with the level's
  threshold (`HCLH_lock.cpp:165`), but `cluster_id` is the level number
  (`init(L->level)`) and is never incremented: 1 < 4 at a core, 2 < 8 at a
  socket. So a queue that always has a successor keeps the lock. That fits the
  starvation in Stage A; not tested as its cause (the rewrite does not starve
  threads on macOS, where the old code did at 16 threads). The catalog's `design` text
  ("per-cohort CLH queues splice into the parent queue") described HCLH, not
  this code. **Rewritten 2026-12-03** from libslock's (progress log); line numbers
  here are the old file's. The other divergences are in
  `LOCK_LIBRARY_COMPARISON.md`.
- **`hbo` hung because it waited for the lock's value to change while the lock is
  free (2026-12-02, macOS arm64; fixed the same day, user).**
  - *Bug:* `hbo_lock.cpp`'s slow path, when the holder is on another node, waits
    `while (lock_ == is_spinning_[my_node])`. Both are `FREE` when the lock is
    free and nobody of the node is spinning, so a thread that gets there just
    after the release waits until somebody else takes the lock. If nobody does,
    it waits forever. It reaches that branch because a failed compare-and-swap is
    followed by a separate load, which can already read `FREE`, and `FREE` is not
    its own node.
  - *Origin:* in Radović and Hagersten's HBO_GT (from memory, paper not
    rechecked) `is_spinning[node]` holds the *address* of the lock a node mate
    is remote-spinning on, so that only one thread per node does; here it was
    compared with the lock's *value*. It is an algorithm bug, not a fence bug:
    the orderings (acquire CAS, release store) are right, and no run lost updates.
  - *Evidence:* 20 of 48 lock-level runs of 0.2 s hung (2, 3, 4, 8 threads: 4, 7,
    6, 3 of 12). Both hangs sampled with `sample` had the main thread in `join`
    and one worker yielding in that loop. A one-release test (hold, let 1, 3 or 7
    threads queue, release, never lock again) got stuck in 5 of 9 settings;
    `ticket` and `exp_spin` did not. Busy re-acquirers hide it, so it shows at the
    end of a run and in lock-level mode (20 thread-level runs: no hang), which
    fits the host's thread-level Stage A listing no `hbo` hang.
  - *Fix (tested in a scratch copy first, then applied):* wait while a node mate is
    spinning (`while (is_spinning_[my_node] != FREE)`), then set the flag to
    `my_node`. Every thread that sets the flag keeps trying and clears it on both
    ways out, so it cannot stay set. 9 of 9 one-release settings pass (3,000
    rounds each) and 264 of 264 max-benchmark runs (1-24 threads, both modes, 12
    each). Throughput against the current code 0.95-1.07 at 1, 2, 4, 8 threads
    (within this Mac's noise). Node mapping is still made up (TODO(topology)).

- **2026-11-30, Linux CXL host (step 2).** `threadripper`: AMD Ryzen
  Threadripper 7960X, one socket, 24 physical cores/48 logical CPUs, x86-64;
  kernel `7.0.0-mk1+` (`#4 SMP PREEMPT_DYNAMIC`, build date Aug 12, 2026).
  CPUs 0–47 and cores 0–23 are all on socket 0 / NUMA node 0; SMT siblings
  are CPU IDs 24–47. Thus the available near-socket pinning cores are core
  IDs 0–23 (the only CPU-bearing socket/node); NUMA node 1 has no CPUs.
  At 03:24 UTC, node 0 had 15,268 MB total / 653 MB free and node 1 had
  124,876 MB total / 48,253 MB free; distances were 0→1 = 50 and 1→0 = 255
  (node self-distances 10). Governor `powersave`, AMD boost enabled, SMT
  enabled; `amd-pstate-epp` is active. Evidence: `/tmp/lock-host-step2.txt`
  (`lscpu`, CPU topology, `numactl --hardware`, sysfs governor/boost/SMT).

- **2026-11-30, previous `tigon_cxl` run OOM.** The existing suite
  `data/suites/20261129T212644048095-tigon_cxl` is still recorded as
  `running`; its active child is `dram/ycsb-uniform-sites-latch`, configured
  with process placement on node 0 and sweep `4, 11, 18, 25, 32, 39, 46`
  (`stop = 47`). At 02:53:56 UTC the kernel reported
  `CONSTRAINT_MEMORY_POLICY,nodemask=0` and killed `bench_ycsb` plus a
  `python3` process while node 0 had only about 50–70 MB free; node 1 still
  had about 48 GB free but was excluded by the DRAM run's node-0 binding.
  This is a NUMA-node-local OOM, not a Tigon lock crash; the killed suite
  could not record a completed run. The sweep also reaches 39 and 46 threads,
  above this host's 24 physical cores and contrary to the suite's topology
  precondition. Evidence: kernel journal at 02:53:56 UTC,
  `data/suites/20261129T212644048095-tigon_cxl/suite.json`,
  `dram/ycsb-uniform-sites-latch/config.toml` and `suite.log`.
  The 49 current-attempt and 71 archived-attempt Tigon summaries for this
  YCSB RMW workload all have positive latch acquisitions but
  `btree.write_locks = 0`; that zero is expected because RMW updates rows in
  place, not B-tree keys (README, Tigon workload notes). The interrupted
  suite has no `.shim.txt` files, so it provides no shim-claim counts to
  interpret. As a positive control, the completed TPC-C smoke run recorded
  ticket claims of 3,971,690 latch locks and 45,637 B-tree locks at 4
  threads, with both sites' acquisitions nonzero
  (`data/runs/20261129T212511800806-tigon_tpcc/run.json`).

- **2026-11-30, host step 3 test and inventory results.** Python unittest:
  124 passed. `ninja -C build test`: 9/10 passed; Meson's
  `mutex_factory_smoketest` timed out after 30.53 s, with output ending at
  `lamport` before the next catalog entry, `lamport_sleeper`. Meson supplied
  `MALLOC_PERTURB_=127`; `LamportSleeperLock::init` mallocs `x`, `y` and `b`
  without initializing them, so the timeout is consistent with entering its
  semaphore wait on uninitialized state. No lock code was changed. The
  inventory binary already existed; `venv/bin/python -m scripts inventory
  --no-build` generated 90 Linux x86-64 fact rows (compiler 15.2.0), but its
  Checks section has 38 entries: 33 shared-state/TLS warnings and 5 wait
  policy mismatches. The TLS evidence includes `__stack_chk_fail` in the
  same disassembly facts and may be stack-protector TLS rather than lock
  state; the five wait-policy mismatches need review. The generated facts and
  tables are left in the worktree but are not committed because Checks are
  required to be empty. Evidence: `build/meson-logs/testlog.txt`,
  `inventory/facts/linux-x86_64.csv`, `inventory/LOCK_INVENTORY.md`.

- **2026-11-30, host step 3 completed.** Initialized `LamportSleeperLock`'s
  allocated `x`, `y` and per-thread `b` state; the previous smoke-test
  timeout is fixed, with all 10/10 Meson tests passing. Corrected the Linux
  inventory parser to preserve `#1` in GNU-demangled lambda symbols, follow
  template-named PLT entries, and exclude the x86-64 `%fs:0x28` stack
  canary from lock TLS findings. The inventory now has 90 Linux x86-64 facts
  (compiler 15.2.0) and an empty Checks section; `wait_spin`,
  `dijkstra_nonatomic_sleeper`, `lamport_sleeper` and `mcs_sleeper` show OS
  waits, while `yang` shows
  `sched_yield`. Python tests: 126 passed. Evidence:
  `build/meson-logs/testlog.txt`, `tests/test_inventory.py`,
  `inventory/facts/linux-x86_64.csv`, `inventory/LOCK_INVENTORY.md`.

- **2026-11-30, host step 4 attempted (inconclusive).** The complete x86-64
  sweep produced 540 rows and exited 0. `unfenced_ticket` had zero failures
  and hangs in all 15 lock-level runs, so it does not meet the check's
  acceptance condition; its source documents that x86 ordering hides this
  missing-fence bug. `null` failed all 30 runs as expected. Five additional
  lock-level hangs occurred at 2 threads: `threadlocal_ticket` (1/5),
  `tree_bl_elevator` (3/5), `tree_bl_elevator_nca` (1/5),
  `tree_lamport_elevator` (2/5) and `tree_lamport_elevator_nca` (2/5);
  all other rows had zero failures and hangs. No `linux-x86_64` check entry
  was added because the positive control did not validate the harness.
  Evidence: `fence-x86.txt`, `lib/lock/unfenced_ticket_control.cpp`,
  `scripts/fence_check.sh`.

- **2026-11-30, host step 5 pinning smoke test.** Run
  `data/runs/20261130T051451595139-max-pin-compact` completed on `threadripper`
  (Linux 7.0.0-mk1+, Ryzen Threadripper 7960X); governor `powersave`, boost
  enabled, SMT enabled. `run.json` records `pinning.mode=compact` and the
  topology order. Across 40 raw CSVs (100 worker rows), every worker was
  pinned; `cpu_start` and `cpu_end` matched its compact CPU assignment
  (0–3), and `node_end` was 0 for all rows. At run time node 0 had 3,608 MB
  free and node 1 had 48,297 MB free. Evidence: the run folder's `run.json`
  and `raw/*.csv`.

- **2026-11-30, host step 6 Tigon check.** Run
  `data/runs/20261130T051643355686-tigon_tpcc` completed on `threadripper`
  (Linux 7.0.0-mk1+, Ryzen Threadripper 7960X; `powersave`, boost and SMT
  enabled; node 0 had 3,476 MB free and node 1 had 48,297 MB free). All four
  points were written (ticket and `tigon_baseline`, 4 and 8 threads).
  Ticket shim stats had `claimed_on_first_use=0`, `peak_live_threads` 5/6
  and 9/10, and positive latch and B-tree claims. Both locks recorded
  positive commits/s and nonzero latch acquisitions and B-tree writes;
  `tigon_stats.csv` has four rows. Commits/s: ticket 119,774 (4T) and
  167,969 (8T); baseline 147,056 (4T) and 229,488 (8T). Evidence:
  the run folder's `run.json` and `tigon_stats.csv`.

- **2026-11-30, host step 7 screen (incomplete, OOM).** The short screen
  selected all 36 environment/workload/site runs, 11 locks and 7 thread
  counts (4, 11, 18, 25, 32, 39, 46); its estimate was 2 h 18 min. It
  started `dram/ycsb-uniform-sites-latch` in tmux and reached the 32-thread
  points. At 05:21:48 UTC the kernel reported
  `CONSTRAINT_MEMORY_POLICY,nodemask=0`; at 05:21:52 it killed `bench_ycsb`
  (about 4,989 MB anonymous RSS). The CXL node still had about 48 GB free,
  but the process was bound to node 0. The OOM also killed the monitor's
  `sleep` and other low-memory processes. The tmux screen ended without an
  exit marker; `suite.json` and the child `run.json` remain `running`, and
  the screen did not complete. No full matrix was started. Evidence:
  `data/suites/20261130T051906862079-tigon_cxl/suite.json`,
  `suite.log`, `dram/ycsb-uniform-sites-latch/logs/0.log`, partial `raw/`
  files, and the kernel log at 05:21:48–05:21:52 UTC.

- **2026-11-30, memory follow-up for host step 7.** The failed child config
  and log show uniform YCSB RMW at 32 workers, 32 partitions and 50,000 keys
  per partition: 1.6M records. Each value has ten `FixedString<100>` fields;
  `FixedString` stores 101 bytes per field, so the value payload alone is
  about 1.51 GiB. The Linux inventory reports 2,104 bytes per MCS instance at
  32 threads, or about 3.14 GiB across 1.6M record locks; the run's shim
  limit is 34 threads, and the suite estimates another 128 bytes per shim
  wrapper (about 0.19 GiB). Even this conservative estimate is about 4.83
  GiB before B+-tree metadata and other runtime allocations. The suite's
  startup snapshot had 4,639 MB free on node 0 versus 48,202 MB on node 1.
  The runner binds the entire DRAM process with `numactl --membind=0`, and
  the kernel recorded `CONSTRAINT_MEMORY_POLICY,nodemask=0` before killing
  `bench_ycsb` at about 4,989 MB anonymous RSS. This supports node-0-local
  memory exhaustion, rather than an MCS algorithm crash; the failed 32-thread
  point has no completed MCS statistics. Separately, zero B-tree write
  counters for this RMW workload are expected because it updates records in
  place. Evidence: the failed suite's `suite.json`,
  `dram/ycsb-uniform-sites-latch/config.toml` and `logs/0.log`;
  `apps/tigon_db_bench/tigon/benchmark/ycsb/Schema.h`,
  `apps/tigon_db_bench/tigon/common/FixedString.h`, and
  `lib/lock/mcs_lock.cpp`; `inventory/facts/linux-x86_64.csv`; `scripts/config.py`
  and `scripts/runner.py`; kernel log at 05:21:48–05:21:52 UTC. No suite
  settings were changed and no benchmark was retried. Ask the user before
  changing the workload size, thread count or placement.

- **2026-11-30, focused MCS/32 reproduction.** Re-ran only the failed
  `dram/ycsb-uniform-sites-latch` point with the same YCSB RMW workload,
  50,000 keys per partition, 32 workers, MCS at the latch and process
  placement on node 0; the suite config was not edited. It ran in a separate
  tmux session with a one-second node-memory/process monitor and live kernel
  journal; both observer processes were bound to node 1 and protected from
  OOM selection. The benchmark was marked as the preferred OOM victim to
  avoid collateral kills. The run's startup snapshot reported 3,707 MB free
  on node 0 and 48,112 MB on node 1. At 05:41:34 UTC, node 0 briefly fell to
  210,168 KB free while node 1 retained 49,258,416 KB and swap had only
  3,504 KB free. The kernel recorded
  `CONSTRAINT_MEMORY_POLICY,nodemask=0` and killed `bench_ycsb` (PID 2686534)
  at 4,458,180 KB anonymous RSS. The kernel log contains no other killed
  process. At the same time systemd reported the run's transient
  `tmux-spawn-...scope` failed with result `oom-kill` (4.3 GiB peak, 5 MB
  swap peak); `systemd-oomd` was inactive. The run pane disappeared without
  writing its exit marker, and the suite and run JSON remain `running`.
  Thus the benchmark is conclusively killed by a node-0 memory-policy OOM;
  the shell/window disappearance coincides with the transient tmux scope's
  OOM failure, but the kernel's explicit killed-process record names only
  `bench_ycsb`, not the shell. Evidence:
  `data/suites/20261130T053949Z-tigon_cxl-mcs32-diagnostic/pre-run.txt`,
  `runtime-monitor.log`, `kernel.log`, `suite-console.log`, `suite.json`,
  `dram/ycsb-uniform-sites-latch/run.json`, and the system journal at
  05:41:34 UTC. No other DRAM screen points or the full matrix were started.
  Recorded in commit `e816180`.

- **2026-11-30, CXL-node MCS/32 comparison.** Ran only
  `cxl/ycsb-uniform-sites-latch` with MCS, 32 workers, 50,000 keys per
  partition, and process placement on node 1; the suite config was not
  edited. The selected child run completed 1/1 points with exit 0. The suite
  container is marked incomplete because only this one of 36 possible runs
  was selected; no full screen or matrix was started. At peak,
  `bench_ycsb` reported 6,123,940 kB RSS (about 5.84 GiB); `numastat -p`
  attributed about 5,976 MB to node 1 and 4 MB to node 0. Node 1 started
  with 48,175 MB free and remained above about 41,900 MB; node 0 retained
  about 4.2 GB free. No OOM occurred. The shim reported 1,600,032 claimed
  mutexes (including 32 additional claims beyond the 1.6 million records)
  and 32 peak live threads. Tigon recorded 721,739 commits/s and
  14,438,709 latch acquisitions. `btree.write_locks=0` is expected for this
  in-place YCSB RMW workload, not a missing latch count. Evidence:
  `data/suites/20261130T055018Z-tigon_cxl-mcs32-node1/pre-run.txt`,
  `runtime-monitor.log`, `suite-console.log`, `suite.json`,
  `cxl/ycsb-uniform-sites-latch/run.json`,
  `cxl/ycsb-uniform-sites-latch/logs/0.log`, and
  `cxl/ycsb-uniform-sites-latch/logs/mcs-32.shim.txt`.

  The workload configuration makes partitions equal to worker count, and
  each partition contains 50,000 records, so this point creates 1.6 million
  records and per-record latches. Keys per partition increase record/value
  and lock counts linearly. Partition count also increases those counts;
  it is not an independent extra cost here because the configuration sets
  partitions from threads. Thread count has the stronger coupled effect:
  each MCS lock reserves a cache-line-strided queue node per configured
  thread (`shim_max_threads=threads+2`). Inventory measurements grow by
  64 bytes per thread per lock (2,104 bytes at 32 threads; 4,152 at 64).
  Thus, with fixed keys per partition, record count grows with threads and
  per-lock MCS state grows with threads too, making MCS memory roughly
  quadratic in thread count. This point's value payload, extrapolated MCS
  state for 34 shim threads, and 128-byte-per-record shim wrappers total
  about 5.02 GiB before B-tree metadata and other process allocations,
  consistent with the observed 5.84 GiB RSS. The same point's successful
  node-1 run versus the reproduced node-0 OOM confirms a node-local memory
  capacity problem, not an MCS algorithm failure. No workload-size or
  thread-count changes were made. Scaling derivation: the suite's
  `partition_ratio` and key settings, Tigon's
  `apps/tigon_db_bench/tigon/benchmark/ycsb/Database.h` and
  `Schema.h`, `apps/tigon_db_bench/tigon/common/FixedString.h`,
  `lib/lock/mcs_lock.cpp`, `lib/utils/region_layout.hpp`, and
  `inventory/facts/linux-x86_64.csv`.

- **2026-11-30, DRAM thread caps, and what else lives on node 0.** Peak
  memory (VmHWM) of each candidate point was measured on the CXL node, so an
  overshoot could not OOM node 0: both sites (`latch,btree`), the two
  largest locks (mcs and linear_bl_elevator; the worse is shown), one
  repetition. GiB, with the run length in brackets:

  | experiment | 4 threads | 11 | 18 | 25 |
  |---|---|---|---|---|
  | ycsb-uniform | | | 2.52 (5 s) | 4.13 (5 s) |
  | ycsb-hot | | | 2.23 (3 s) | |
  | ycsb-index | | | 2.55 (3 s), 2.84 (5 s) | 4.65 (5 s) |
  | tpcc-payment | 1.03 (3 s), 1.28 (5 s) | 2.29 (3 s), 2.73 (5 s) | 6.25 (5 s) | |
  | tpcc-mixed | 1.51 (3 s), 1.97 (5 s) | 3.58 (3 s), 5.17 (5 s) | 10.54 (5 s) | |
  | tpcc-neworder | 2.95 (3 s), 4.49 (5 s) | 11.06 (5 s) | 19.48 (5 s) | |

  TPC-C NewOrder and Mixed insert rows, each with its own lock, so their
  footprint also grows with run time (NewOrder at 4 threads: 2.95 GiB at
  3 s, 4.49 GiB at 5 s). The rule is a peak under 3.0 GiB at the suite's
  `seconds = 3`: YCSB 18 threads, Payment 11, Mixed 4, NewOrder 4. In DRAM
  that is 3, 2, 1 and 1 sweep points against CXL's 7 (`--list`). The caps
  assume `seconds = 3`: at 5 s NewOrder's first point no longer fits node 0.
  A first part of an end-to-end DRAM check agreed with the CXL numbers:
  `dram/ycsb-uniform-sites-latch+btree`, 18 threads, all 11 locks, on node 0
  itself peaked at 2.51 GiB (linear_bl_elevator; mcs 2.47, bakery 2.23).

  What the three OOM events show about node 0 (15,268 MB; 2.5 GB is tmpfs
  and swap is full at 8,185 of 8,191 MB, so nothing can be paged out). The
  kernel's task table at 05:21:53 and 05:41:33 lists 8.2-8.4 GiB of anonymous
  memory on node 0: `bench_ycsb` held 4.6-4.8 GiB and 4.25 GiB, and the rest
  was other processes (`MainThread` and `copilot-runtime`, 0.4-0.85 GiB each;
  `tgrep` 0.26 and 0.48 GiB). Those two OOMs were the benchmark's own
  footprint. Killing the shell: at 05:21:54 the kernel killed `sleep`, `bash`
  and `rg` of the session (`session-1035.scope`, `oom_score_adj` 300) and
  another user's `pulseaudio` and `at-spi2-registryd` (adj 200) before
  `bench_ycsb` (adj 0) at 05:21:58; this fits the kernel's scoring, where an
  adj of 300 outweighs a benchmark that is still growing. In the 05:41
  reproduction the benchmark had adj 1000, so only it was killed, and the
  run's tmux scope then failed with `oom-kill`. At 06:32:16, during the DRAM
  check, the benchmark held only 0.2 GiB but node 0 ran out: two `tgrep`
  processes (the Copilot SDK's text-search index server; the instances now
  running are children of the VS Code server's `copilot-runtime`) held 3.70
  and 2.60 GiB. The kernel killed the session's `sleep`, `pulseaudio` and
  `dbus-daemon` (uid 110) and one `tgrep`, the other has since exited, and
  the benchmark survived. The check
  was stopped there and not retried. So the caps bound the benchmark's own
  footprint but cannot protect against other tenants of node 0 growing: look
  at `numactl --hardware` before a DRAM run. Not done, needs a decision:
  giving the benchmark `oom_score_adj` 1000 in the runner so it is killed
  before the shell, and limiting `tgrep`. Evidence (gitignored):
  `data/footprint/` (`samples.log`, `samples-t4.log`, `samples-3s.log`,
  `runs/`, `verify-samples.log`, `verify-node0.log`, `dram-verify.console.log`);
  `journalctl -k` at 05:21:54, 05:41:34 and 06:32:16.

- **2026-11-30, Linux CXL host setup (step 1).** Created `venv/` from
  Python 3.14.4 and installed `requirements.txt`; `meson setup --reconfigure
  build` and `meson compile -C build` succeeded. Tigon build succeeded, with
  patches 0001, 0002 and 0003 reported already applied; outputs are
  `build/apps/tigon_db_bench/bench_ycsb` and `bench_tpcc`. Evidence:
  `/tmp/lock-host-step1.log`; host repository at `a3850f4`, submodule
  `c52628e4ee4f42c70e4dbbe5ae4d0c7a23c8c972`.

- **Tigon lock sites (2026-11-28).** Where an injected lock meets Tigon, in a
  default run (TwoPL, one process): the per-record latch
  (`protocol/TwoPL/TwoPLHelper.h`, taken around every read, write and 2PL
  lock change of a record, one at a time) and, now, the B+-tree node latch
  (`common/btree_olc/BTreeOLC.h`). TwoPL is NO_WAIT: the 2PL locks are bits
  in the record's `tid`, changed under the latch, and a conflict aborts the
  transaction. So the injected lock does wait, but only for other threads'
  latch holds (a bit test and a row copy), never for a transaction. Not
  injected: Tigon's lock-free machinery (epoch reclamation, the CXL ring
  buffers, executor counters), the CXL B+-tree (`btree_olc_cxl`, Pasha
  protocols), and `std::mutex` users (thread pool, WAL; off the default path).
- **No B+-tree node is ever reclaimed in Tigon (2026-11-29).** Its
  epoch-based reclamation is disabled: `addRetiredNode` is a no-op ("EBR is
  kind of disabled now", `common/btree_olc/EBR.h`), so a node removed by a
  merge is leaked, never filled with 0xff. The race flagged on 2026-11-28 (a
  thread waiting for a writer in the mutex of a node deallocated meanwhile)
  therefore cannot happen in this Tigon; counted in the stress test with
  deletes: 0 nodes deallocated. If reclamation is turned back on, the
  deallocator now keeps each node's mutex intact (patch 0003), so the waiter
  still finds a valid, unlocked mutex.
- **The counting-network locks hang at the B+-tree site (2026-11-29).**
  `bitonic_*` and `periodic_*` (BitonicCountingLock, PeriodicCountingLock)
  hang intermittently in the stress test with deletes: `bitonic_cas` 1 in 5
  runs with the B+-tree site alone, `bitonic_cas`, `bitonic_bakery`,
  `bitonic_bl`, `periodic_lamport` seen. Sampled: every thread waits inside
  `BitonicCountingLock::lock` for its grant, readers waiting for a writer
  and merges taking their next node. Never with the latch site alone. With
  the reader wait removed (readers restart instead of taking and releasing
  the node's lock) 16 of 16 runs passed; every other lock family passes with
  it. A liveness problem in those locks under bursts of lock and immediate
  unlock on an otherwise idle instance, most likely; not reproduced by the
  max benchmark, where every thread hammers one lock. The harness leaves
  them out at the B+-tree site; none is in the CXL matrix. To investigate.
- **Tigon's B+-tree read its version word relaxed (2026-11-28).**
  `readLockOrRestart` and `iteratorEnter` loaded the optimistic version with
  `memory_order_relaxed`, so the node reads validated against it could be
  done first (by the compiler anywhere, by the CPU on arm64). In an arm64
  stress test with the B+-tree site on and `boulangerie` as its lock, 5 of
  277 runs inserted into a full leaf or lost a key; with an acquire load 0
  of 276 (and 0 of 60 with `ticket` either way). Fixed in the lock-sites
  patch (an acquire load is the same `mov` on x86). Tigon's original code,
  with its restart back-off, showed no failure in 60 runs.
- **Locks that cannot be Tigon's latches (2026-11-28).** Tigon needs one
  independent lock per record and per node, two held at once in the tree.
  Locks with class-level or thread-local state (inventory facts) share it
  between instances: `clh`, `cohortMCS`, `halfnode`, `hopscotch_local`,
  `mcs_local`, `mcs_malloc`, `mcs_sleeper`, `ring_ticket`,
  `threadlocal_ticket`. Under the stress test `clh`, `cohortMCS` and
  `halfnode` hung with the B+-tree site on, `hopscotch_local` even at the
  latch site alone. The harness leaves them out of Tigon runs. Every other
  registered lock (82, controls and `hbo` aside) passed at both sites,
  fence-free where verified.
- **Tigon lock memory (2026-11-28).** Every latch is claimed when Tigon
  creates it, so a run allocates one lock per record: YCSB at 32 workers,
  one partition each (6.4M records), about 1.3 GiB with `ticket`, 14 GiB
  with `mcs` or `bakery`, 41 GiB with `wf_bitonic_cas` (inventory
  `bytes_32`). Sized for 128 threads, as before, it was about 4× more.

- **Tigon throughput read as zero (2026-11-30, host).** On the host's DRAM
  runs, `tigon_baseline` and `uninjected` always plotted 0, and so did some
  injected locks. Cause, in the harness: Tigon prints its rates as C++
  doubles, so a million commits/s or more reads `1.23457e+06`, and the
  runner took the integer before the exponent from Tigon's
  `Global Stats: total_commit:` line, i.e. 1 commit, split over the threads.
  That line is also a per-second rate, not a total, so every Tigon CSV held
  the rate instead of rate × seconds (plotted throughput low by the run's
  seconds, the same for every lock). Fixed: the runner reads `average
  commit:` with its exponent and writes rate × seconds;
  `python -m scripts.tigon_stats repair <folder>` rewrites recorded CSVs from
  the per-point summaries (`logs/*.tigon.json`, which always parsed the
  exponent, as did `tigon_stats.csv`). Checked on Tigon in a Linux container
  (docker amd64, Tigon under qemu-user since its `libcxlalloc` needs AVX).

- **First full `tigon_cxl` suite (2026-12-01, analysis of the host run
  `data/20261130T084033586247-tigon_cxl`, 36/36 runs, 6,072 points, none
  failed; read from `tigon_stats.csv`).** Repetition noise is small (median
  spread 0.6% CXL, 1% DRAM; DRAM TPC-C 3.4%).
  - *No lock beats `tigon_baseline` at the latch site* (latch or
    latch+btree runs), in any workload or environment: over the CXL sweep
    (geometric mean) the best injected lock (`exp_spin`) reaches 0.54–0.91
    of it, `bakery` 0.20–0.78.
    `uninjected` is 0.95–1.09 everywhere, so the site code is free; the loss is
    injection (the shim path plus the lock's out-of-line memory, an extra miss
    per acquire). The latch is almost never contended: at most 0.3% of
    acquisitions find it held, even in Payment and ycsb-hot (TwoPL NO_WAIT
    turns conflicts into aborts, not latch queues), so the algorithms differ
    only on the uncontended path. Extra thread time per latch acquisition vs
    the baseline (ycsb-uniform): `exp_spin` 11–40 ns in DRAM and 23–72 ns on
    CXL at 2–18 threads (157 at 46), `system` 27–98 / 52–144 (206), `bakery`
    43–134 / 75–264, growing to 1,240 ns at 46 threads (it scans every
    thread's slot). A slower latch holds 2PL locks longer, so the abort rate
    rises with it (CXL Payment at 46 threads: baseline 0.35, `exp_spin` 0.41,
    `system` 0.53, `bakery` 0.69).
  - *At the B+-tree site, locks reach parity* (geometric means 0.84–1.10;
    the wins are at 2 threads only, ≤10% on the mean and ≤4% worst rep
    against the baseline's best), and the one place they win is the
    optimistic tree's restart storms: CXL ycsb-index at 42–46 threads, baseline
    restarts jump from about 2M/s to 4–143M/s, and one of the two 46-thread
    baseline reps of the btree run fell to 733k commits/s (the other 2.51M),
    while `uninjected` (pthread mutex at the tree) held 2.52M in all four of
    its reps across the btree and latch+btree runs with restarts flat at 1.6M/s. Two
    reps are too few: needs more repetitions at 38–46 threads.
  - *Among injected locks* (same shim cost) the order is the same in DRAM
    and on CXL: `exp_spin` > `cxl_fast_exp` ≈ `ticket` > `szymanski` > `mcs` >
    `linear_bl_elevator` > `bakery`; against `system` on the full CXL sweep,
    `exp_spin` is 1.07–1.44×. Part of that is a shim artifact: `system`'s
    impl calls `pthread_mutex_lock`, which re-enters the shim as a
    passthrough and increments the global `g_passthrough` atomic on every
    acquisition (`passthrough_locks` ≈ `shim_acquisitions` for `system`), so
    `system` / `uninjected` overstates the cost of injection.
  - *`burns_lamport` collapses* on contended latches from 6–10 threads (ycsb-hot,
    Payment, NewOrder, Mixed, ycsb-index at the btree site; DRAM and CXL): 0
    commits in 81 points, abort rate → 1, latch acquisitions down to tens per
    second. Not a hang (every point finished). Not yet explained.
  - *CXL vs DRAM* (process bound to the node; shared threads only): the
    baseline on CXL runs at 0.62–0.66 of DRAM on ycsb-index (scans,
    pointer-chasing), 0.72–0.83 on ycsb-uniform (falling with threads),
    0.84–0.98 on TPC-C, 0.92–0.97 on ycsb-hot (hot set cached). Injected
    locks lose a little more on CXL than the baseline at the latch site
    (ycsb-uniform 0.67–0.73 vs 0.78) because their memory adds misses.
    The DRAM node also hosts every CPU and other tenants: free memory at run
    start ranged 228 MB to 3.5 GB.
  - *Harness bug:* the shim copies `MUTEX_SHIM_STATS_FILE` into a 256-byte
    buffer (`stats_file[256]`); the host's paths are 255+ characters, so every
    point of a lock wrote one truncated file and no run kept `shim_stats`
    (blank `shim_*` columns). Only each lock's last point survives. Fixed
    2026-12-01 (`PATH_MAX`; a longer path warns and goes to stderr).

- **Injection cost: why, and the fix (2026-12-01).** Per latch acquisition,
  Tigon's own spinlock is one cache line: the record's metadata holds the
  latch next to the 2PL word. An injected lock went mutex header ->
  ShimMutex (a separate allocation: owner, depth, shadow mutex, counter) ->
  the lock object (another allocation, called through its vtable) -> for
  `ticket`, `mcs`, `bakery`, `szymanski`, `burns_lamport`, `cxl_fast_exp`,
  the lock's region (a third, from `init()`): two or three dependent loads,
  each a miss when the record is cold, about twice as slow on CXL (which
  matches the measured overhead doubling from DRAM to CXL). On top of that:
  writes to the ShimMutex line on every acquire and release (owner, depth,
  acquisitions), a blocking lock behind every try (no native trylock), for
  `system` a shared atomic increment per acquisition (its inner glibc mutex
  re-entered the shim and counted as a passthrough), and per claimed mutex a
  factory lookup by name, two or three mallocs, a shadow
  `pthread_mutex_init`, three shared atomic counters and, in every
  `pthread_mutex_init` of the process, a global spinlock (the ignore set's
  erase). NewOrder claims about 2.6M latches a second at 46 threads, inside
  the measured window. The shim now has site paths for registered mutexes
  (`MUTEX_SHIM_SITE_PATH`; README "How it works"): **A, direct** —
  `{magic, lock*, owner}` in the mutex, no ShimMutex; **B, inline** — the lock
  object built in the mutex's 32 spare bytes (glibc x86-64) and called
  without its vtable, for `spin`, `hard_spin`, `exp_spin`; `auto` picks
  inline where it fits. The claim path looks the factory up once, counts per
  thread, and skips the spinlock when the address was never ignored;
  passthroughs from the shim's own calls are no longer counted. Memory per
  claimed lock drops by the ShimMutex (~80 B + malloc overhead) on direct
  and by everything on inline: in a 4-thread container run of YCSB mixed at
  both sites (202k claimed mutexes) peak RSS was 395 MB wrapper, 378 direct,
  374 inline for `exp_spin`. Expected on the host: inline `spin` close to
  `tigon_baseline` on ycsb-uniform (same exchange, same line), direct
  between; what stays between direct and the baseline for the other locks
  is their own out-of-line memory, the target of step C. Measured by the
  `shim_paths` screen (next finding): as expected.
  - *Step C, co-located storage (implemented 2026-12-01, site path
    `colocated`):* Tigon asks the shim once how many bytes a latch's lock
    needs (`mutex_shim_site_storage`), allocates each record's TwoPL metadata
    with that much room after it (one 64-byte-aligned allocation: latch, 2PL
    word, then the storage at byte 56), and registers the latch with it
    (`mutex_shim_register_at`; Tigon patch 0004). The shim builds the lock
    object at the start of the storage (its vtable pointer in the latch's
    line) and, while the lock's `init()` runs, ALLOCATE takes memory from
    the rest (`lib/utils/lock_storage.hpp`: blocks of 64 bytes or more on a
    cache line, smaller ones on 16 bytes; FREE leaves it alone). The size is
    measured once by building the lock at each 8-byte offset from a line
    and taking the largest. Acquisition is the direct path's (same header),
    so colocated against direct measures placement alone. Storage per lock
    at 48 shim threads (46 workers), macOS arm64: `spin`/`exp_spin` 16 B,
    `ticket` 64, `cxl_fast_exp` 49, `szymanski` 280, `bakery` 3,160, `mcs`
    3,184. Only the TwoPL record latch gets storage: the other latch-site
    mutexes (HashMap stripes) and the B+-tree's (page-sized nodes; no path
    effect in the screen) go direct. A lock that allocates outside ALLOCATE
    (`new`, `malloc`) keeps that memory on the heap.
  - *Why `mcs` and `bakery` gain little from it (prediction, to be tested by
    `shim_colocated.toml`).* Co-location moves bytes, not accesses. An
    uncontended `mcs` acquisition writes the thread's own queue node and
    swaps the tail; release reads the node and compares-and-swaps the tail.
    This library's `mcs` keeps one node per thread *per lock* (so a thread
    can hold several), 64 bytes each, and the tail after all of them: with
    the lock co-located, the object is in the record's line but the node
    (at 64 × thread id) and the tail (3 KB on) are lines of their own, cold
    in a uniform workload, as before. It saves one miss of three. `bakery`
    reads every thread's entry on each acquisition, 48 lines at 46 threads,
    wherever they sit (the adjacent-line prefetcher may help a little, as
    the entries are now contiguous with the record). Meanwhile each record's
    metadata grows from 64 bytes to about 3.2 KB, so records spread over
    50× more pages (TLB misses). The total memory is the same as before (the
    3 KB per lock was already allocated, apart). What would change `mcs`:
    nodes per thread rather than per lock (a small per-thread pool indexed
    by how many locks the thread holds, as Linux's qspinlock does), which
    makes the lock one 8-byte tail, small enough to be inline; for `bakery`
    nothing short of a different algorithm, or packing the numbers instead
    of a line each (≈7 lines instead of 48 at 46 threads, at the price of
    false sharing under contention). Both are lock changes: ask first.
- **`shim_colocated` screen: co-location removes most of what `ticket` and
  `system` pay beyond the spinlock; `mcs` gains a little, `bakery` nothing
  (host run 2026-12-02 07:40–08:19 UTC, `72847da` with Tigon patch 0004
  applied by build.sh; 1 repetition of 2 s; the host's suite file was
  edited to threads 4–44 in steps of 5, NewOrder to 29; copied here as
  `data/ELEVATOR_SET_COMPARISON.md`, host folder
  `data/suites/20261202T074041602778-shim_colocated`).** Every
  `@colocated` point co-located every record latch (2.2M at 44 threads on
  ycsb-uniform; 14.5M by the end of NewOrder at 29, inserts included).
  - *CXL ycsb-uniform*, commits against `tigon_baseline` (geometric mean over
    9 thread counts) and extra thread time per latch acquisition (median):

    | lock | direct | colocated | ns direct → colocated |
    |---|---|---|---|
    | `exp_spin` (inline 0.98, −2 ns) | 0.91 | 0.94 | 160 → 112 |
    | `ticket` | 0.81 | 0.93 | 274 → 59 |
    | `system` | 0.79 | 0.94 | 264 → 61 |
    | `mcs` | 0.73 | 0.79 | 389 → 304 |
    | `bakery` | 0.45 | 0.46 | 1,499 → 1,651 |

    NewOrder (CXL, 4–29 threads, the smoothest run): inline `exp_spin` 0.95
    (49 ns), colocated 0.94 (52), direct 0.91 (92); `ticket` 0.86 → 0.94
    (146 → 63 ns), `system` 0.88 → 0.93 (116 → 63), `mcs` 0.60 → 0.61,
    `bakery` 0.51 → 0.52. ycsb-hot and Payment agree within their noise
    (Payment: `ticket` 0.93 → 0.99, abort rate 0.366 → 0.350 against the
    baseline's 0.349).
  - *Reading:* co-located `ticket` and `system` cost what co-located
    `exp_spin` does, so their own memory was most of their injection cost
    (≈200 ns of ≈270 on ycsb-uniform). What is left for every non-inline
    lock is the direct header's protocol (the owner compare-and-swap before
    the lock's own atomic, the virtual call, the second owner store):
    ≈50–110 ns, the gap between colocated and inline `exp_spin`. `mcs`
    loses one miss of three, `bakery` none, as predicted.
  - *Found held:* co-location halves the direct path's inflation (Payment,
    14–44 threads: direct 0.26–0.32% of acquisitions, colocated 0.16–0.18%,
    baseline 0.075%, inline 0.063%): the miss inside the try's window is
    shorter.
  - *Memory:* `ticket` unchanged (2.71 → 2.72 GB at 44 threads); `mcs` and
    `bakery` +7–15% (ycsb-uniform 9.4 → 10.2 GB; Payment 22.1–22.6 →
    24.1–24.8 GB): one 3.1 KB block per record rounds up to a larger
    allocator size class than the separate 64-byte metadata and 3 KB region.
  - *Caveats:* one repetition. CXL Payment `mcs` at 39–44 threads collapsed
    (0.14–0.30, abort rate 0.68–0.81) on both paths while needing 18–24 GB
    with 10.7 GB free on node 1 at the run's start: suspect. Node 1 had
    7.5–11 GB free for all CXL runs but NewOrder (53 GB). Node 0 had
    157–878 MB free: the DRAM points (4 threads) are not usable
    (`uninjected` 0.88–0.89 on YCSB).
- **The wrapper's try can deadlock two nested holders (2026-12-01).** The
  wrapper's `pthread_mutex_trylock` reads the owner word with a plain load
  and, if it reads free, waits in the lock (no native trylock). A thread
  holding mutex A that tries B, while another holds B and tries A, can miss
  the other's owner store (still in its store buffer: the SB pattern) and
  both wait. `tests/preload/registered_sites_victim.c` (nested phase without
  a barrier) hangs every wrapper run within seconds on arm64 (`spin`,
  `ticket`, `system`). Tigon's B+-tree is not affected in practice: between
  holding a node and trying the next it compare-and-swaps the node's version,
  which orders the store. The direct path claims the owner with a
  compare-and-swap (passes 150/150 stress runs without the barrier); inline
  locks have a native try. Fixed 2026-12-01 at the user's request, after
  the `shim_paths` screen: the wrapper's try claims the owner with the same
  compare-and-swap (one locked instruction per try), and its owner stores
  after acquiring are release stores. The victim's bare phase now runs on
  every path: 90/90 wrapper stress runs pass on arm64 (6 locks × 15, 8
  threads, 50,000 iterations), where every wrapper run hung before. The
  wrapper's acquisitions are otherwise unchanged; its tries in data from
  before this fix (2026-11-30 suite, 2026-12-02 screen) are the old ones.
- **`shim_paths` screen: inline removes the injection cost, direct about
  half (host run 2026-12-02 02:41–03:15 UTC, `ee8d59f`, 1 repetition of
  2 s, full thread sweep 4, 18, 32, 46 on CXL; DRAM capped by `sweep_max`;
  host folder `data/suites/20261202T024138683818-shim_paths`).**
  All 369 injected points took the intended path (`shim_site_path`), with
  `claimed_on_first_use` 0. One repetition: single points move by up to
  ±7% on ycsb-uniform and far more on Payment and ycsb-hot, so only
  ycsb-uniform is read point by point.
  - *ycsb-uniform, the clean measurement* (abort rate 0, the latch found
    held in ≤0.008% of acquisitions). Commits against `tigon_baseline`,
    geometric mean over the sweep:

    | | inline | direct | wrapper |
    |---|---|---|---|
    | CXL `spin` / `exp_spin` | 1.00 / 0.99 | 0.89 / 0.89 | 0.77 / 0.80 |
    | DRAM (4, 18) | 0.99 / 0.99 | 0.92 / 0.91 | 0.83 / 0.83 |
    | CXL `ticket`, `mcs`, `system`, `bakery` | | 0.78, 0.72, 0.80, 0.45 | 0.71, 0.64, 0.76, 0.42 |

    (`uninjected` 0.97 CXL, 1.00 DRAM.) As thread time per latch
    acquisition over the baseline's (threads / acquisitions per second; the
    baseline's own is 716–2,194 ns on CXL): inline `spin` −41 to +33 ns,
    which is noise; `spin@direct` 80, 78, 201, 352 ns at 4, 18, 32, 46
    threads; `spin@wrapper` 198, 271, 505, 608. In DRAM: inline −2 to 15,
    direct 31–81, wrapper 89–169. The step from inline to direct is the one
    dependent load to the lock object: 2.5–4× dearer on CXL, and growing
    with threads (the table grows with them, 50,000 keys a worker, so
    fewer lock objects stay cached). Beyond that, `ticket` on direct costs
    another 130–245 ns, its own memory: the target of step C.
  - *Latch-bound TPC-C Payment and ycsb-hot* (noisy) keep the order:
    Payment on CXL inline 0.98 / 1.02, direct 0.93 / 0.88, wrapper
    0.74 / 0.86 (`uninjected` 0.91); ycsb-hot inline 1.11 / 1.01, direct
    1.03 / 0.96, wrapper 0.92 / 0.90. The abort rate follows latch speed as
    before (Payment at 46 threads: baseline and inline 0.35, direct 0.37,
    wrapper 0.39–0.40, `bakery` 0.64–0.71).
  - *Found-held counts are not comparable across paths.* Tigon tries the
    latch first. Inline is a real try and matches the baseline (Payment
    0.05–0.06% of acquisitions vs 0.07%). Direct reports 0.18–0.31%: its
    try claims the owner word, then waits in `lock()` through the miss on
    the lock object, so the latch reads as held for that much longer
    (direct's try is also two locked instructions, the owner swap and the
    lock's own). The wrapper reports 0.10–0.15% and, on ycsb-uniform at
    32–46 threads, none at all: its try reads free and then waits in
    `lock()`, so a wait it causes is never counted.
  - *Memory.* Peak RSS, ycsb-uniform at 46 threads (2.3M latches): `spin`
    2.91 GB wrapper, 2.72 direct, 2.69 inline (ShimMutex ≈ 80 B a latch,
    the lock object 16 B); Payment at 46: 2.64, 2.12, 2.01 GB (−24%).
    `mcs` and `bakery` are 3.5 KB a lock at 46 threads (a cache line per
    thread per lock): 10.9 GB on ycsb-uniform, 22–27 GB on Payment and
    NewOrder at 46, so the path changes their footprint by 1–2%. These
    per-thread arrays cannot sensibly sit next to each record: step C helps
    small locks (`ticket`, `system`, `cxl_fast_exp`) most.
  - *B+-tree site (ycsb-index):* no effect of the path, as expected (few node
    mutexes, cached; readers are optimistic): `exp_spin` 0.97 inline, 1.09
    direct, 1.08 wrapper. The baseline's restart storm at 46 threads on CXL
    reappeared (3.4M restarts/s and 3.1M lock waits/s against 0.1–0.4M
    restarts and ≤16k waits for every injected lock and `uninjected`), yet
    the baseline kept 2.14M commits/s. `spin@direct` at 46 fell to 717k
    with few restarts: the slow mode of 2026-11-30's 733k baseline rep, not
    a path effect (`spin` inline and wrapper were at 1.74M and 2.07M).
  - *NewOrder at 46 threads is bimodal* independent of lock and path:
    ≈160k commits/s at abort rate 0.45–0.52 (`spin` on all three paths,
    `exp_spin` direct and wrapper, `ticket`) or 410–475k at 0.17–0.20
    (`uninjected`, inline `exp_spin`, `ticket@wrapper`); the baseline at
    258k. 46 workers on a 48-CPU node plus Tigon's own threads; one
    repetition cannot separate this from a lock effect. At 4–32 threads:
    `spin` inline 1.03, 1.18, 0.90; direct 0.96, 1.03, 0.94; wrapper 0.96,
    0.96, 0.85.
  - *DRAM points lost to node-0 memory, not to the shim.* 10 of 80 DRAM
    points were SIGKILLed (OOM) at 18 threads: `mcs@wrapper` on ycsb-uniform;
    `mcs`, `bakery` on both paths on ycsb-hot (2.2–2.5 GB, killed while
    loading); on ycsb-index `uninjected`, `spin`, `spin@direct`,
    `exp_spin@direct`, `ticket@wrapper` (1.2 GB). Node 0 had 2,266 MB free
    at the first DRAM run, 806 MB at ycsb-index and 98 MB when the CXL runs
    began (run.json `numactl --hardware`). The surviving 18-thread
    ycsb-index points are invalid (baseline 46k commits/s against 1.2M at 4
    threads; the others 50k–2.2M), and DRAM `mcs` at 18 on ycsb-uniform
    (0.44, 2.5 GB) is suspect. Node 1's free memory also fell, from 52.6 GB
    to 27.2 GB over the CXL runs, while NewOrder's `mcs` and `bakery` at 46
    threads peaked at 24–27.5 GB in 2 s: a 3 s run of those points may not
    fit. Cause of node 1's drop not known (other tenants or page cache).
  - *Verdict:* steps A and B do what they were meant to: for locks that fit
    in the mutex the injection cost is gone, and the direct path halves
    it for the rest. What remains for them is the pointer to the lock
    object and the lock's own memory, which is step C.

- **Stage A, CXL half: behaviour follows how a lock waits and hands over,
  not its family (host run 2026-12-02 09:10-17:46 UTC, `8c7dda6`, suite
  `data/20261202T091037002938-lock_characterization`, environment `cxl` only:
  lock memory on node 1, everything else in DRAM; 83 locks x 3 workloads x
  threads 1-72 compact x 3 reps of 3 s; 7,415 of 7,470 points, the other 55
  hangs). Analysed with `python -m scripts characterize`; scores below are
  over 1-24 threads (one per core), relative to the median lock (1 = typical).**
  - *Conditions:* governor `powersave`, boost on, load average 11.6 when the
    run started (the suite header's quiet-machine and clock steps were not
    applied). Median repetition spread 5% (contended), 7% (light), 13% (roof).
  - *Five behaviours* (average-linkage groups of relative throughput; adjusted
    Rand index with the inventory: wait policy 0.77, family 0.16, ordering
    0.16):

    | group | locks | uncontended ns (1 thread, roof) | ns per acquisition at 24 threads (roof) | releaser retakes (roof, 24 thr) | beyond the cores |
    |---|---|---|---|---|---|
    | handoff | 52: queue, ticket, elevator, network and counting locks, `hmcs`, `cohortMCS`/`Ticket`/`PTicket` | 29 (median) | 175-1050, median 700 | 0% | bimodal: some repetitions 100-1000x slower |
    | barging test-and-set | `exp_spin`, `spin`, `hbo` | 26-38 | ~100 (one core keeps the lock) | ~100% | degrades (worst 0.4-0.6) |
    | test-and-set or yield | `system`, `cpp_std`, `cxl_fast_exp`, `hard_spin`, `cohortTAS`, `dijkstra`, `lamport`, `yang`, `yang_sleeper` | 23-38 | 380-730 | mostly ~100% | holds or degrades |
    | sleepers | `wait_spin`, `lamport_sleeper`, `dijkstra_nonatomic_sleeper` | 410-450 (a wake per release) | ~1,200 | ~0% | holds (worst 0.7-0.85) |
    | O(n) scans | `bakery`, `boulangerie`, `knuth`; also `peterson` (O(n^2), 4.8 us at 24), `szymanski` | 23-38 | 550-1,100 | 0% | collapses (worst ~1e-4) |

  - *Collapsed:* Burns-Lamport used as a blocking lock (`burns_lamport` and the
    `*_bl` network and counting locks: 7 locks) runs ~1,000x below the median
    from 4-8 threads (corrected 2026-12-02: first recorded as "from 2"; at 2
    threads they run at 0.15-0.97 of it, except `burns_lamport` on roof at
    0.007), starving some threads (Jain 0.07-0.37, slowest thread 0), and
    accounts for most hangs (at 72 threads, and `periodic_bl`/`lw_periodic_bl`
    at 24 and 48). The same algorithm as the elevators' waker, only tried,
    makes the best handoff lock. `clh` (8.7 us uncontended) is an artifact: it
    ALLOCATEs a node per acquisition, an mmap in the -Dhardware_cxl build.
    `knuth_sleeper` polls with sleeps (34 us at 24 threads).
  - *Other hangs:* `tree_lamport_elevator` once at 2 threads, `threadlocal_ticket`
    4x at 8-12 threads, `lw_periodic_bakery` once at 16, `yang_sleeper` once at
    32: liveness bugs to chase.
  - *Patterns inside the handoff group:* padded linear elevators hand over
    fastest (175-217 ns at 24 threads; MCS 394, ticket 799); the packed `_nca`
    variants take longer by an amount that depends on the lock (corrected
    2026-12-02: first recorded as 3-4x for all): linear elevators 3.2-4.3x,
    `hopscotch` 2.3x, tree elevators 1.4-1.5x, `mcs` 1.2x; tree elevators
    take 3.4x longer than linear. Uncontended, RMW-free locks tend to be
    cheaper (median 25.7 ns, quartiles 24.7-29.0, against 32.5, 26.6-40.9),
    but the ranges overlap, and the DRAM screen does not show it (next entry) (`linear_cas_elevator` 23 ns uses an exchange,
    `bakery` 37 ns does not) and the cause is untested; the first version of
    this entry claimed they are the cheapest because no locked instruction
    reaches CXL memory. Designs B, F and G of the counting locks (`seq_`, `bo_`, `hb_`)
    pay ~820-890 ns per uncontended acquisition, 30x the rest. In the light
    workload the counting designs (`wf_`, `lw_`, `bo_`, `skew_`) keep 56-89% of
    their throughput from 24 to 48 threads where queue, ticket and elevator
    locks keep 2-13% (medians of bimodal points: to confirm).
  - *Champions on CXL, by family (score; usable as many instances unless
    noted):* spin `exp_spin` 1.90 (= `spin` 1.84 within noise); elevator
    `linear_bl_elevator` 1.57 = `linear_lamport_elevator` 1.55, both RMW-free;
    counting `wf_bitonic_cas` 1.34 (`wf_bitonic_bakery` 1.23 RMW-free);
    queue `mcs` 1.31 (`mcs_malloc` 1.39 has shared state); ticket `ticket`
    1.06 (`threadlocal_ticket` 1.31 and `ring_ticket` 1.28 have shared
    state); software `yang` 1.26, also robust beyond the cores; system
    `system` 1.11 = `cpp_std`; network `periodic_cas` 0.99, all eight non-BL
    network locks within 0.93-0.99. Hierarchical (`hbo` 1.71, `hclh` 1.60,
    `hmcs` 1.34): undecided, see the next point.
  - *Placement escapes:* in the `cxl` environment only ALLOCATE'd memory and
    the lock object go to node 1. `hbo`, `hclh`, `hmcs`, `cohortTAS`,
    `cohortTicket`, `cohortPTicket`, `cohortMCS`, `elevator`, `mcs_malloc`,
    `threadlocal_ticket` and `mcs_sleeper` keep their hot state in
    `new`/`malloc`/`vector`/static memory (DRAM), `ring_ticket` part of it; their
    CXL results are DRAM results. The DRAM screen agrees for them (next entry).
  - *Against the old CHAMPIONS_SET (Mac, unpinned):* confirmed `exp_spin`,
    `mcs`, `linear_bl_elevator`, `periodic_cas` (tie), `wf_bitonic_cas`;
    replaced `tree_lamport_elevator` (1.07) by `linear_lamport_elevator` (1.55),
    `bitonic_bakery` (0.93) by `wf_bitonic_bakery` (1.23) as the RMW-free
    counting lock; `cohortTicket` (1.13, unfair: Jain 0.25) and `hclh`
    (unfair: slowest thread 0.2%) wait for DRAM; `seq_periodic_cas` (0.78),
    `bo_bitonic_cas` (0.74), `hb_*` (0.69-0.71) are the slow-path designs.

- **Category review (2026-12-02, user's request; applied the same day, see the last point):**
  - *The family says what a lock is, not how it behaves.* Stage A's groups
    matched the wait policy (adjusted Rand index 0.77), not the family (0.16) or
    the ordering (0.16), over all 83 locks of the CXL run. With only the 41 kept
    locks: CXL wait 0.58-0.70, family 0.09-0.12, depending on the number of
    groups; DRAM screen wait 0.30-0.58, family about 0. Kept locks on CXL fall into: handoff (queue, ticket,
    elevator, network, counting, `hmcs`, `cohortPTicket`), barging
    test-and-set (`exp_spin`, `hbo`), other test-and-set or yield
    (`hard_spin`, `cxl_fast_exp`, `cpp_std`, `dijkstra`, `lamport`, `yang`,
    `yang_sleeper`), sleepers (`wait_spin`, `lamport_sleeper`,
    `dijkstra_nonatomic_sleeper`), scans (`bakery`, `boulangerie`, `knuth`),
    singletons (`peterson`, `szymanski`, `hclh`), collapsed (`burns_lamport`,
    `knuth_sleeper`, `clh` on CXL).
  - *One entry contradicts its catalog ordering:* `hclh` is "bounded overtaking"
    but starves threads: at 24 threads on CXL roof the slowest thread made 4,059
    acquisitions, the median 119,268, the fastest 6.8M (over 3 repetitions the slowest made 1,501-4,059); in DRAM at 12 threads one
    group of four made 20k each, another 2.0M. Its high throughput scores come
    with that. `hmcs` is close to fair (Jain 0.89).
  - *Series and comments out of date:* `QUEUE_SERIES` lacks `hopscotch`;
    `SPIN_SERIES` lacks `cxl_fast_exp`; `SOFTWARE_CLASSIC_SERIES` leaves `yang`
    out though it is the best software lock on contended in both environments;
    the champions header calls `tree_lamport_elevator` the best RMW-free elevator
    (the linear ones are faster); `clh` "slow" holds on CXL only; no set or
    command uses `TICKET_`, `QUEUE_` or `HIERARCHICAL_SERIES`; 8 comparable locks
    are in no set (`anderson`, `cohortPTicket`, `hbo`, `hmcs`, `yang`,
    `yang_sleeper`, `knuth_sleeper`, and `umwait`, not run here).
  - *Applied (2026-12-02, user):* families kept; `characterize --save-groups`
    writes `inventory/behaviour_groups.csv` and the inventory shows the group,
    barging and worst fairness beside each lock (catalogued locks only, so
    removed ones do not shift the groups); `hclh` catalogued unfair; `hopscotch`,
    `cxl_fast_exp` and `yang` added to their series, which changes only the
    `base` set (27 to 29 locks); stale comments fixed. The saved groups come from
    the CXL run of the 83-lock library (40 of the kept locks; `anderson` was
    `ring_ticket` there): regenerate them after the full run. Not changed:
    `CHAMPIONS_SET` (after that run, with the user), and seven comparable locks
    still in no set (`anderson`, `cohortPTicket`, `hbo`, `hmcs`,
    `knuth_sleeper`, `yang_sleeper`, `umwait`): the TODO in Phase 8.

- **Stage A, DRAM screen against the CXL run (2026-12-02,
  `data/20261202T214213121590-lock_characterization-dram`; per-lock table in
  its `cxl_vs_dram.csv`): the two agree on which locks are good; the DRAM half
  is a screen, not the matching experiment.**
  - *What it is:* 1 s, 1 repetition, threads 1-12 (the CXL run: 3 s, 3
    repetitions, 1-72), same 83 pre-pruning locks, same commit `8c7dda6`
    (dirty), same host and governor. All 1,245 points ran, no hang. It says
    nothing about 16-72 threads, so the "handoff locks are bimodal past 24
    threads" entry is still untested. Its noise was measured by one pair only:
    `system` and `cpp_std` (same mutex) differ by 5% (median of 15 points), 34%
    at one.
  - *CXL roof, repetition 0, was disturbed at low thread counts:* median
    throughput 0.71 of DRAM at 1 thread and 0.85-0.86 at 2-4, against 0.94-1.01
    in repetitions 1-2. Load average was 11.6 when that run started, 1.1 for
    DRAM. The 1-4 thread roof medians of the CXL run carry some of this
    (1-thread spread 32% of the median).
  - *Agreement:* scores over 1-12 threads rank alike (Spearman CXL vs DRAM:
    roof 0.95, contended 0.92, light 0.82, all 83 locks); the kept locks agree
    within 19% on roof 35 of 39, contended 37, light 39 (`clh` and
    `burns_lamport` left out). The barging flag agrees for all 41 kept locks.
    Family champions are the same in 19 of 27 (workload x family) cells;
    7 of the other 8 are within 8% (ties), the eighth is `clh`.
  - *Contended, 8-12 threads: about 10% slower on CXL, where the state moved.*
    Median CXL/DRAM 0.87-0.90 for locks whose state is on node 1 (32) or partly
    (35), 0.98-1.00 for the 8 whose state stayed in DRAM (`hclh`, `hmcs`,
    `cohortTAS`, `cohortPTicket`, `threadlocal_ticket`, `mcs_malloc`,
    `mcs_sleeper`, `yang_sleeper`). Permutation p = 0.04/0.01 (node 1), 0.001
    (mixed). Suggestive only: 30 such comparisons were run, the groups were
    drawn from the source after the per-lock ratios had been seen, the 8
    controls are mostly hierarchical or sleeping locks, and DRAM is one
    repetition. Nothing of the kind at 1-4 threads, where a lock's lines may
    stay inside one L3 (untested). A clean test: one lock, node 0 vs node 1
    object memory in the same build.
  - *Unexplained:* `hard_spin` and `cxl_fast_exp` are 23-55% faster on CXL in
    the contended workload at 8-12 threads; the CXL repetitions agree within
    about 5%. One DRAM repetition.
  - *`clh`:* the `ALLOCATE` in `lock()` is an `mmap`+`mbind`+`munmap` in the CXL
    build: 8.7 us per acquisition on CXL, 32 ns in DRAM, where it scores 1.17
    roof, 1.19 contended, 1.03 light (`mcs`: 1.41, 1.23, 1.03). Judge the algorithm by
    the DRAM row until it allocates once.
  - *Corrects earlier entries:* the uncontended RMW-free advantage (25.7 vs
    32.5 ns) is not in DRAM (24.8 vs 25.5 ns, 1 thread roof) and in CXL varies
    by repetition (34.8/25.3/25.8 vs 39.6/27.3/33.9 ns), so it is not supported.
    The packed `_nca` factors (linear 3.2-4.3x) are at 24 threads on roof, which DRAM
    has not run; at 8-12 threads both environments give 1.7-2.6x (linear) and
    1.3-1.7x (`hopscotch`, 1.2-1.8x contended for the linear ones), and `mcs_nca`
    costs 1.2-1.6x (more than the 1.2x recorded for 24 threads).
    `burns_lamport` collapses by 2 threads on roof, 4 on contended and light,
    in both environments.

- **Full Stage A on the pruned library, first run (2026-12-03,
  `data/20261203T015739701249-lock_characterization`, commit `3b8fccd` dirty): the
  CXL contended and light runs are unusable from 12 threads up. CPUs 8 and 10 were
  being taken by something else; it is not a CXL effect.**
  - *What it is:* 41 locks, both environments, 3 s, 3 repetitions, 1-72 threads, 01:57Z
    to after 09:24Z. cxl/light was still running when copied (1,124 of 1,230 points).
    Code from before the `hbo` fix, the sleeper fences and the `clh`/`hclh`/`anderson`
    rewrites. Times below are estimated (3.6 s per point; the log has no timestamps).
  - *The contradiction:* cxl/contended, median over the common locks, against the
    2026-12-02 CXL run: 0.95-1.01 at 1-8 threads, then 0.16, 0.08, 0.06, 0.06, 0.04, 0.18
    at 12, 16, 24, 32, 48, 72.
  - *Two CPUs, always the same.* For locks whose threads progress independently
    (`exp_spin`, `cpp_std`, `yang`, `wait_spin`, ...), the threads pinned to CPUs 8 and
    10 get 0.05-0.28 of their usual share in every cxl/contended and cxl/light block of
    12-48 threads that could be measured, except the first (below); the others get
    about 1. Their SMT siblings, 32 and 34, get 0.97-1.01 at 48 threads, so the
    cores were not throttled. No thread left its pinned CPU.
  - *Why it looks like a 10-50x collapse:* a lock that hands over in order waits for
    the thread on CPU 8 or 10 at every turn. Barging, yielding and sleeping locks let
    the others go on: at 12 threads `exp_spin`, `cpp_std`, `hbo`, `wait_spin`, `yang`,
    the sleepers keep 0.9-1.1 of the old run while `mcs`, `ticket`, `bakery` and every
    elevator and counting lock fall to 0.01-0.3.
  - *Why 1-8 threads look fine:* compact pinning uses CPUs 0-7 there, so those points
    would be clean whatever happened on 8 and 10.
  - *The onset is inside one block.* cxl/contended, repetition 0, 12 threads: the first
    18 locks run (17 comparable) match the old run (0.96-1.02), then `lamport` is at 0.77, and from `knuth`
    on the handoff locks are at 0.03-0.4. That is about 07:08:45Z, with the same
    binary, memory and CPUs. It lasts to the end of the data. The same two CPUs were
    already starved in cxl/roof repetition 2 at 48 threads (about 06:53Z).
  - *Not the code:* between `8c7dda6` and `3b8fccd` the max benchmark's source, its
    harness and `cxl_utils.hpp` are unchanged (only a build dependency and the lock
    registry), and cxl/roof repetitions 0-1 reproduce the old run.
  - *What took the CPUs: unknown.* Work bound to those CPUs (another tenant's pinned
    process, or interrupt handling) fits: an unbound process would have moved to the
    idle CPUs. The host's task count was about 1,600-1,640 in the first four runs'
    `run.json`, 1,873 and 1,890 in the last two. Nothing recorded names a process.
  - *Other disturbed stretches:* dram/roof repetition 2, 24 threads and parts of 32 and
    72 (about 03:04-03:14Z; CPUs 19-21 at 0.13-0.15 in the 24-thread block);
    dram/contended repetition 0, 16 threads (7 locks, under a minute, about 03:26Z);
    dram/light 48 and 72 threads, repetitions 1-2 (some locks); cxl/roof repetition 2,
    24-72 threads (about 06:48Z on).
  - *Usable:* dram, all three workloads, as the median of 3 repetitions up to 32
    threads (one disturbed repetition does not move a median); cxl/roof repetitions
    0-1 up to 32 threads; cxl/contended and cxl/light at 1-8 threads. Do not use:
    cxl/contended and cxl/light from 12 threads up, and the 72-thread points as a
    ranking. `characterize` does not know this: do not regenerate the behaviour groups
    or the champions from this suite.
  - *What the usable part says.* DRAM reproduces the 2026-12-02 screen (0.98-1.02).
    CXL/DRAM on roof, median lock: 0.99, 0.99, 0.95, 0.91, 0.88, 0.87, 0.83, 0.81 at 1, 2, 4,
    8, 12, 16, 24, 32 threads (repetitions 0-1 of both).
  - *Past 24 threads, the "handoff locks are bimodal" entry:* in DRAM they are not, up to
    48 threads: the median handoff lock keeps 0.91-0.92 of its 24-thread throughput at
    32 threads (roof, contended) and 0.80-0.84 at 48 (light: 0.89 and 0.57, with
    disturbed 48-thread repetitions); 0.11-0.23 at 72. In cxl/roof at 48 threads it is
    0.128, 0.806 and 0.013 M/s by repetition, against 2.0-2.2 in DRAM. No starved CPU
    shows in repetitions 0-1, so open: a CXL effect, or brief preemptions, which a
    run using all 48 CPUs cannot avoid. The old CXL run spreads as widely there.
  - *Faster on CXL than in DRAM:* `hard_spin` and `cxl_fast_exp` again (1.26 and 1.23,
    contended, 8 threads), now with 3 DRAM repetitions, so it is not noise. Not
    explained. On roof both, and `exp_spin`, are 98-100% reacquisitions by the last
    holder, so their throughput there is mostly one thread running alone. A confound in every
    CXL/DRAM ratio so far: the DRAM build takes a lock's memory from `new`/`malloc`,
    the CXL build from an `mmap` of its own per allocation (page-aligned), so the two
    differ in layout as well as node. The control is the CXL build with
    `placement = "locks", node = 0`: not run.
  - *Hangs (50 s timeouts), `burns_lamport` at 72 aside:* `lw_periodic_cas` 4 times (12 and 16
    threads), `hbo` once (16, old code) and `tree_bl_elevator` once (32), all in the
    disturbed runs. Not explained by it: `tree_bl_elevator` at **2 threads**, cxl/roof
    repetition 1 (about 06:11Z, quiet); `tree_lamport_elevator` hung at 2 threads on
    cxl/roof in the old run, so the tree elevators likely share a rare deadlock (2 of 81
    CXL executions at 2 threads, 0 of 45 in DRAM: too few to say it needs CXL).
    `yang_sleeper` once at 72 threads (cxl/roof repetition 1), a known-defective lock.

- **Full Stage A on the pruned library, second run (2026-12-03 10:05-17:42Z,
  `data/20261203T100503573411-lock_characterization`, commit `1422c81`, recorded as
  dirty though the suite file matches the commit; what was dirty is not recorded):
  usable at 1-32 threads in both environments, and it agrees with the 2026-12-02 CXL
  run, so the first run's contradiction was the host.**
  - *What it is:* the suite's 42 locks, 3 workloads x threads 1-72 compact x 3
    repetitions of 3 s, DRAM and CXL (placement = locks); 7,550 of 7,560 points.
    Governor `powersave`, boost on (the header's clock steps were not applied); load
    average 1.5 at the start. Analysed with `python -m scripts characterize --out`
    (output kept outside the run folder).
  - *Disturbances: five short stretches, each in one repetition, on changing CPUs* (the
    first run: always 8 and 10). dram/light repetition 0 at 12-32 threads (about
    12:44-12:54Z) and repetition 1 at 8-12 (13:07-13:12Z; CPUs 2-3); cxl/roof
    repetition 1 at 24-32 (a few locks) and repetition 2 from 24 threads (14:57Z on;
    CPUs 7-9); cxl/contended repetition 0 at 12 threads (15:17-15:19Z; handoff locks at
    0.01-0.6 of the other repetitions, no single CPU starved); cxl/light repetition 2 from
    12 threads (17:26Z on; CPU 2, then 19-21). Only 8 of 1,680 points at 2-32 threads have a
    median under 0.6 of their best repetition: `knuth` and `szymanski` cxl/roof 24,
    `szymanski` dram/light 12, `cohortPTicket`, `hmcs`, `ticket` cxl/roof 32, and
    `lamport_sleeper` at 2 (a noisy sleeper). Usable: medians at 1-32 threads. Not as a
    ranking: 48 threads (next) and 72 (oversubscribed).
  - *Reproduces.* Unchanged locks against the first run, median over locks: DRAM
    0.92-1.01 at 1-32 threads (light 0.86-0.99); CXL 0.92-1.01 at 1-8. Against the
    2026-12-02 CXL run (commit `8c7dda6`): 0.93-1.02 at 1-32 threads in all three
    workloads, where the first run fell to 0.05-0.13 (contended, 12-32 threads).
  - *48 threads is not a CXL effect.* With every CPU in use, the median handoff lock
    keeps 0.12-0.51 of its 24-thread throughput in DRAM and 0.07-0.49 on CXL
    (undisturbed repetitions), against 0.87-1.06 at 32 threads in both: a preempted
    waiter stalls every handoff lock. This settles the question left open by the first
    run's entry.
  - *CXL against DRAM, lock memory only on CXL: small for most locks.* Geometric mean
    over 2-24 threads: contended 0.84-1.14, light 0.89-1.11, roof 0.57-1.20, leaving out
    `burns_lamport` and `yang_sleeper` (1.27-1.33). On roof, the locks that scan
    per-thread arrays lose most (`bakery`, `szymanski` 0.77, `boulangerie`, `peterson`
    0.81, `knuth` 0.57 with the two bad points above), then the tree elevators, the
    networks and the `seq_`, `hb_`, `wf_bitonic_cas` counting locks (0.82-0.88). Not
    slowed: the linear elevators, `hmcs`, `cohortPTicket`, `hopscotch`, `anderson`
    (0.97-1.11). `hard_spin` and `cxl_fast_exp` are faster on CXL again (1.12-1.20,
    contended and roof). On roof the last holder retakes every acquisition in both
    environments. Still not explained; the previous entry's layout confound still applies.
  - *The rewritten locks, first host data.* `clh`: 1.5-290x the old code on CXL at
    1-8 threads (the old one allocated a node per acquisition), up to 1.5x on DRAM roof;
    level with `mcs` (score 1.21 against 1.19, within noise in 5 of 6 regimes). `hclh`: fair
    now (Jain 1.0 on roof at 8-24 threads, the old 0.41-0.64), at 0.3-0.9x of the old
    roof throughput; an uncontended acquisition takes 47 ns (21.5 M/s; the old 37 M/s,
    most locks 43). `anderson`: 0.7-1.5x the old `ring_ticket`, ahead of `ticket` in all six
    regimes (1.22 against 0.97). `ttas` (new): 1.12, with `hard_spin` 1.15 and
    `cxl_fast_exp` 1.16; third in dram/contended (1.27). `hbo` after its fix: barging (on
    roof the last holder retakes every acquisition), unfair at 24 threads (Jain 0.68,
    slowest thread 0.09 of its share), 0.25-0.6 of the old roof throughput at 12-32
    threads, and among the slowest on contended and light (0.58-0.66, with `peterson`
    and the sleepers): its back-off is long for a 200 ns critical section. The sleepers
    after their fences: within noise of before.
  - *Hangs, lost updates.* No lost update in 7,550 executions. Hangs: `burns_lamport` in
    all 9 CXL executions at 72 threads (in DRAM it finishes, at about 13 acquisitions in
    3 s; at 8-24 threads its Jain is 2/N: two threads take every acquisition);
    `lw_periodic_cas` once (12 threads, cxl/light repetition 2, inside a disturbed
    stretch, like its 4 hangs in the first run). No tree-elevator hang (one each at
    2 threads in the two earlier CXL runs).
  - *Champions proposed by `characterize`* (scores over 1-24 threads, all regimes):
    spin `exp_spin` 1.65 (its lead is roof, where it barges; on contended and light
    the spin locks are at 1.01-1.27); elevator `linear_bl_elevator` 1.37
    (`linear_lamport_elevator` 1.35, within noise in every regime); ticket `anderson`
    1.22; counting `wf_bitonic_cas` 1.22; queue `clh` 1.21 (`mcs` 1.19); hierarchical
    `hmcs` 1.17 (`hbo` 1.13, `hclh` 1.05, `cohortPTicket` 1.03; one socket and made-up
    clusters, so none is hierarchical here); software `yang` 1.07 (`bakery` 0.99);
    network `periodic_cas` 0.91 (`bitonic_bakery` 0.86, within noise in 5 of 6). Against
    `CHAMPIONS_SET`: `hclh` and `tree_lamport_elevator` no longer lead (the linear
    elevators, 1.26-1.37, beat the tree ones, 0.96-1.02, in every regime). Not applied:
    the user decides.
  - *Behaviour groups:* adjusted Rand index with the inventory: wait policy 0.65,
    ordering 0.22, family 0.10 (the 2026-12-02 CXL run: 0.77, 0.16, 0.16). Not saved
    (`--save-groups` not run).

- **Pruning proposal (2026-12-02, from the Stage A CXL data, the inventory
  and the source; the user asked which locks are redundant or do not run as
  described). Applied 2026-12-02 as the user decided (decisions log), which
  differs from the tiers below.** All 93
  registered locks are classified once (checked by script):
  - *Keep (25):* the controls `null`, `broken`, `unfenced_ticket`; `system`;
    `exp_spin`, `hard_spin`, `cxl_fast_exp`; `ticket`; `mcs`, `hopscotch`;
    `bakery`, `dijkstra`, `lamport`, `yang`; `linear_bl_elevator`,
    `linear_cas_elevator`, `tree_bl_elevator`, `linear_bl_elevator_nca`
    (the false-sharing control); `periodic_cas`, `bitonic_bakery`;
    `wf_bitonic_cas`, `wf_bitonic_bakery`, `lw_periodic_cas` (Design A, the
    only network-ordered design), `seq_bitonic_cas` (B), `hb_bitonic_cas` (G).
  - *Tier 1, remove: duplicates, single-instance copies, or not the lock their
    name says (23):* aliases `bakery_nonatomic`, `dijkstra_nonatomic`,
    `lw_bitonic_cas` (runs B), `lw_bitonic_bakery` (runs C); shared-state
    copies of kept algorithms `mcs_malloc`, `mcs_sleeper`, `clh` (also a node
    allocated per acquisition), `threadlocal_ticket` (not a ticket lock, one
    lock per process, a lost-wakeup window: 4 hangs at 8-12 threads),
    `cohortMCS`; not as described: `elevator` (an MCS queue that yields,
    below `hopscotch` in every workload: 0.81 vs 1.23), `skew_bitonic_cas` and
    `skew_periodic_cas` (a ticket lock plus a modelled overhead, not the skew
    filter; the closest pair in the library, 0.038), `cohortTAS` (no handoff
    within a cohort), `cohortTicket` (no cap on local handoffs; Jain 0.25);
    Burns-Lamport as a blocking lock (`burns_lamport`, `bitonic_bl`,
    `periodic_bl`, `lw_bitonic_bl`, `lw_periodic_bl`, `wf_bitonic_bl`,
    `wf_periodic_bl`: ~1,000x below the median, most of the hangs; the class
    stays as the elevators' waker); `cpp_std` (std::mutex over the same
    pthread mutex as `system`: 1.08 vs 1.11, 0.100 apart) and `boost` (the
    same, not built here).
  - *Tier 2, remove: variants that change only a sub-lock, balancer, network
    or layout and measure the same or worse (29):* `spin` (= `exp_spin`,
    0.133); `linear_lamport_elevator` (= `linear_bl`, 0.041),
    `tree_cas_elevator`, `tree_lamport_elevator` (= `tree_bl`); the `_nca`
    copies `linear_cas`, `linear_lamport`, `tree_bl`, `tree_cas`,
    `tree_lamport` elevators, `mcs_nca`, `hopscotch_nca` (packing measured
    1.2-4.3x slower handoff, by lock; one control kept); network `bitonic_cas`,
    `bitonic_lamport`, `bitonic_elevator`, `periodic_bakery`,
    `periodic_lamport`, `periodic_elevator` (all within 0.93-0.99 of each
    other); counting `wf_bitonic_lamport`, `wf_periodic_{cas,bakery,lamport}`,
    `lw_bitonic_lamport`, `lw_periodic_{lamport,bakery}`, `seq_periodic_cas`,
    `bo_bitonic_cas`, `bo_periodic_cas`, `hb_periodic_cas` (balancer and
    network variants; F is G's fallback step, COUNTING_LOCKS.md R5-R7);
    `boulangerie` (= `bakery`, 0.075).
  - *Tier 3, the user's call (16):* hierarchical locks with made-up topology
    on a one-socket host, whose state also escaped the CXL placement: `hbo`
    (in `exp_spin`'s group, not the same: roof 7.78 vs 4.96, contended 0.76
    vs 1.24), `hclh`, `hmcs`, `cohortPTicket`; the OS-wait
    sleepers (target environment lacks kernel waiting; three fail the arm64
    fence-free check; Phase 4 will make waiting a policy, `lockwait::`):
    `wait_spin`, `dijkstra_nonatomic_sleeper`, `knuth_sleeper`,
    `lamport_sleeper`, `yang_sleeper`; dominated designs `net_elevator` (0.98
    vs `linear_bl_elevator` 1.57), `ring_ticket` (Anderson's array lock, 1.28,
    but its holder's ticket is a static thread_local: fix or remove); classics
    that lose everywhere `peterson`, `szymanski`, `knuth`; not measured
    `nsync`, `umwait` (Intel-only).
  - *Run not as described, beyond the removals:* `cxl_fast_exp` has no
    exponential back-off (it yields every 64 failures); `spin` yields after
    every failed attempt; the counting designs B, C (periodic), F and G order
    by a global fetch-add ticket, the network only shapes arrival; the
    hierarchical locks take their topology from the thread id.

- **2026-11-20, roof old vs new (macOS 4P+4E, unpinned).** New/old median
  throughput, geometric mean over 16 cells: 1.05 (warmup 0) and 1.07
  (warmup 0.5); bootstrap 95% CIs contain 1 in 10/16 and 12/16 cells. The
  two consistent shifts:
  - **1 thread: +5–8%** (ticket, mcs, bakery; CI excludes 1 for ticket and
    mcs). The old loop updated two shared, unpadded memory counters in every
    critical section (the thread's iteration count, and the "unfair" count,
    which at 1 thread is incremented every time); the new loop keeps both in
    registers. About 3 ns of a 47 ns iteration. Deliberate: the roof no longer
    charges each reacquire an extra shared write.
  - **exp_spin at 8 threads: −15 to −19%** (CI excludes 1 with warmup). With
    warmup (and the start barrier) all 8 threads contend for the whole window;
    the old run counted the start, when fewer had arrived.
  Data: scratchpad `ab/roof.csv` from this session (not kept in the repo).
- **2026-11-20, calibration.** At 1 thread, added work measured / requested:
  critical 0.88–0.93 at 100 ns, 0.99–1.03 at 500 ns–10 µs; non-critical
  1.00–1.02 throughout. 100 ns critical work is partly hidden by the
  out-of-order core; treat sub-200 ns critical work as approximate.
  Saturation: ticket with 2 µs critical work takes 2.2 µs (2 threads) and
  2.5 µs (4 threads) per acquisition: the critical section plus the handoff.
- **2026-11-20, old Mac data re-plotted with the fairness figure** (paper set,
  1–16 threads, 0.1 s): past 8 threads (oversubscribed) bakery,
  boulangerie and knuth starve threads (slowest thread 0.00–0.06 of the
  mean), while the elevators, ticket and mcs stay near 1. Consistent with
  "wait policy, not family" (those three spin without yielding); to confirm
  pinned on Linux.
- **2026-11-20, exp_spin hands the lock back to its last holder in nearly
  every acquisition** (reacquire share 1.00 at 2–8 threads, roof) while Jain's
  index stays 0.93–0.99 over a 0.3 s window: its unfairness is long bursts,
  invisible to the per-thread totals the old analysis used.
- **2026-11-23, Phase 1 inventory** (`inventory/LOCK_INVENTORY.md`; macOS,
  Apple clang 17, arm64 and x86-64 builds):
  - **"RMW-free" depends on the target.** 29 locks have no atomic RMW in
    `lock()`/`unlock()` on arm64 but only 14 on x86-64, because x86 compiles
    every seq_cst store to `xchg` (checked by hand in `bakery`:
    `choosing[i] = true` is `xchgb`, result unused). This hits the
    software-CXL set (see the claims table). GCC may differ; the CXL host's
    run settles it.
  - **Aliases:** only the two already known (`lw_bitonic_cas` =
    `seq_bitonic_cas`, `lw_bitonic_bakery` = `wf_bitonic_bakery`).
  - **State shared by every instance** in 10 locks. The binary confirms the
    audit's list (clh, halfnode, hopscotch_local, threadlocal_ticket,
    mcs_malloc, mcs_local, mcs_sleeper) and adds three: `cohortMCS` and
    `ring_ticket` keep the holder's node or ticket in a static
    `thread_local` (wrong if one thread holds two instances), and
    `exp_spin`'s back-off counter is a function-local static shared by the
    whole process and never reset (after 7 failed attempts anywhere, every
    failure only yields). The `mcs` and elevator "MUST be singleton"
    comments are stale: their state is per instance.
  - **`cohortTicket` has no cap on local handoffs**, so a cohort with two or
    more busy threads keeps the global lock. Measured (roof, 8 threads =
    2 per cohort, 1 s, twice): per-thread acquisitions 92K–2.2M and
    433K–870K across cohorts, equal within each cohort; `cohortPTicket`
    (cap 64) is even. Ordering recorded as deadlock-free only.
  - **Names that are not what they say:** `elevator` is an MCS queue lock
    that yields on every spin; `threadlocal_ticket` is a round-robin flag
    array, not a ticket lock (and its `name()` is "djikstra"); `cohortTAS`
    releases the global lock on every unlock, so it never hands off within
    a cohort; the `skew_*` locks are ticket locks plus measured overhead (as
    their header says).
  - **`hopscotch_local` still uses the two-slot handoff** the July audit
    found unsound in `hopscotch` (which was redesigned; this one was not).
  - **12 locks never yield, sleep or block while waiting** (bakery,
    bakery_nonatomic, boulangerie, burns_lamport, dijkstra,
    dijkstra_nonatomic, halfnode, hard_spin, hopscotch_local, knuth,
    lamport, peterson): the oversubscription regime will separate them by
    wait policy, as the 2026-11-20 re-plot suggested.
  - **Allocation per acquisition:** `clh` and `mcs_malloc` (one malloc and
    free per lock/unlock).
  - **`futex` cannot be built:** registered under `-Dinc_futex`, but its
    `#include` in `bench_utils.cpp` is commented out.
  - **Memory:** most locks are fixed or linear in threads; 13 grow
    superlinearly (balancer locks with per-thread arrays: Lamport, bakery and
    elevator sync; the skew filter's grid); the `lw_*` locks take 160 KiB at
    1 thread and about 2 MiB at 64.
- **2026-11-23, software-lock store/load audit.** Rule (user): software locks
  use only loads, stores and explicit fences, never atomic RMW. Method: every
  atomic RMW and fence instruction in the x86-64 and arm64 objects mapped to
  its lock source line through the debug info (`llvm-symbolizer --inlining`),
  then each lock read for the three places a load/store lock needs a fence:
  between a write and the following read of other threads' state (needed on
  every ISA), at the end of `lock()` (acquire) and before the releasing store
  in `unlock()` (release; both needed on arm64, free on x86). A lock that
  declares its shared variables `std::atomic` with the default ordering gets
  all three from the compiler instead, differently per target: clang x86-64
  `xchg` (an RMW), GCC x86-64 (expected; unverified here) `mov` + `mfence`,
  arm64 `stlr`/`ldar`. ✓ = explicit fence present; "atomics" = currently
  provided by `std::atomic`; **missing** = neither.

  | Lock | Store/load style | RMW: x86-64 clang / arm64 | Write→read | Acquire | Release | Other |
  |---|---|---|---|---|---|---|
  | `bakery` | `std::atomic`, default order | xchg / none | atomics | atomics | ✓ | |
  | `bakery_nonatomic` | volatile + `Fence()` | none / none | ✓ | ✓ | **missing** | |
  | `boulangerie` | volatile + `FENCE()` | none / none | ✓ | ✓ | **missing** | |
  | `dijkstra` | `std::atomic`, default order | xchg / none | atomics | atomics | atomics | no explicit fence at all |
  | `dijkstra_nonatomic` | volatile + `FENCE()`/`Fence()` | none / none | ✓ | ✓ | **missing** | |
  | `dijkstra_nonatomic_sleeper` | volatile + `Fence()` + semaphore | CAS, fetch-add / same | ✓ | **missing** | **missing** (fence is after the stores) | `goto try_again` after taking the turn is commented out: not the same algorithm as the other two |
  | `peterson` | `std::atomic`, default order | xchg / none | atomics | atomics | atomics | no explicit fence |
  | `knuth` | `std::atomic`, default order | xchg / none | atomics | atomics | atomics | no explicit fence |
  | `knuth_sleeper` | `std::atomic` + semaphores | xchg, CAS, fetch-add / CAS, fetch-add | atomics | atomics | atomics | no explicit fence |
  | `szymanski` | `std::atomic`, explicit seq_cst | xchg / none | atomics | atomics | atomics | no explicit fence; state in a `std::vector`, not `ALLOCATE` (cannot be placed in CXL) |
  | `lamport` (`LamportLock`) | `x`,`y` `std::atomic`; `b[]`,`fast` volatile; `Fence()` | xchg / none | ✓ | atomics (`x`,`y` loads) | atomics (`y = 0`) | also the waker of the `*_lamport_elevator`s and the balancer lock of the `*_lamport` network locks |
  | `lamport_sleeper` | volatile + `Fence()` + semaphore | CAS, fetch-add / same | ✓ | **missing** | **missing** | no fence between `b[i] = true` and `x = i` (arm64 store order); state `malloc`'d |
  | `burns_lamport` | volatile + `Fence()` | none / none | ✓ | ✓ | **missing** | `BnWakerLock` (network locks) is a second copy of the algorithm, same gap; `BnBLSync` adds its own fences |
  | `yang` | volatile + `Fence()` | none / none | ✓ | ✓ | ✓ | complete; state `malloc`'d |
  | `yang_sleeper` | volatile + `Fence()` + semaphores | CAS, fetch-add / same | doorway only | **missing** | **missing** | lacks the July `yang` fixes: read-side fences, zeroed spinners; semaphores `malloc`'d, never constructed |
  | `linear_bl/lamport_elevator` | volatile + `Fence()`, waker lock | none / none (lamport waker: xchg) | ✓ | **missing** | ✓ | bl waker: no fence between clearing the waker flag and the waker lock's `unlock()` (arm64 store order) |
  | `linear_*_elevator_nca` | volatile + `Fence()` | as above | ✓ | **missing** | ✓ | two fences fewer than the aligned version |
  | `tree_bl/lamport_elevator` | `val[]` `std::atomic`; flags volatile; `Fence()` | xchg / none | via waker | **missing** | **missing** on the dequeue path (ring queue is plain memory) | |
  | `tree_*_elevator_nca` | `val[]` and flags `std::atomic` | xchg / none | via waker | atomics | atomics | flags differ in type from the aligned version |
  | `bitonic/periodic_bakery`, `_bl` | volatile + `Fence()` | none / none | ✓ | **missing** on the non-waker path | ✓ | balancer locks complete (`BnBakerySync` is the only bakery with every fence) |
  | `bitonic/periodic/wf_bitonic_lamport` | `LamportLock` balancers | xchg / none | ✓ | ✓ | ✓ | |
  | `wf_bitonic_bakery`, `_bl` | release/acquire atomics + `Fence()` | none / none | ✓ | atomics (acquire) | atomics (release) | third style: no RMW, ordering by acquire/release |

  Consequences: on x86 (the CXL host) only the write→read column matters,
  and it is covered everywhere, by an explicit fence or by `xchg`/`mfence`.
  The missing acquire/release fences matter on arm64 only; the benchmark
  hides them because `criticalSection()` fences after its own store. The
  sleeper variants use RMW through `std::binary_semaphore` (CAS, fetch-add)
  on every ISA. Two fence macros exist (`Fence()` in `lock.hpp`, `FENCE()` in
  `cxl_utils.hpp`); they emit the same instructions, but only `Fence()` has
  the ThreadSanitizer variant.

### Lock variants on the Mac: the wait is the largest difference to the references (2026-12-03)

Apple M1, unpinned, noisy; a screen, not a decision. Details and tables: `LOCK_ALIGNMENT_PLAN.md`,
section 8.

- **Up to 4 threads** no variant or port of the FIFO and hierarchical locks is clearly faster than ours,
  though `mcs+relaxed` does 1 `xchg` in a contended `lock()` where ours does 3 and `ticket+store` releases without a locked
  add. arm64 does not show what those instructions cost on x86.
- **At 6 and 7 threads (8 cores)** FIFO locks that yield after 1024 hints (`mcs`, `ticket`, `clh`,
  `anderson`, `hmcs`) lose 30-45% to versions that never yield, and 2-4x at 8. At 12 and 16 threads
  the never-yielding ones fall to about 1,000 acquisitions per second or fewer; ours keep 100,000-300,000.
- 1024 hints is a count: about 1 us on an M1, longer where `pause` is slow. `+yield20us` and `+yield100us`
  set it in time. They help at 6 threads and are worse at 8 to 16 here.
- **The elevator's exit fence is needed.** An exhaustive store-buffer model strands a waiter without it
  (`tests/models/tso_models.py`). concurrent-locking's elevators leave it out. `yang` needs one full fence
  per level on entry and one on exit, not five and two.
- **Noise:** unchanged copies of our locks read 0.69 to 1.36 against the originals at 8 threads, so the
  Mac cannot resolve small effects there.

## Progress log

- **2026-11-20:** plan written; Phase 0 started.
- **2026-11-20:** Phase 0 implemented (uncommitted): warmup, calibrated work
  in ns, declared work tags, pinning, lost-update exit, failure reasons in
  run.json, fairness figure and CSV for every run, new config keys and flags,
  README, `TODO(topology)` notes, 15 new tests (94 pass). Second pass done on
  macOS; Linux pinning and a pinned old/new check remain for the CXL host.
- **2026-11-23:** Phase 0 committed as `5031da6` (user's go-ahead); Phase 1
  started.
- **2026-11-23:** Phase 1 done on macOS (uncommitted): `apps/lock_inventory`
  probe, `mutex_names()` in bench_utils, `python -m scripts inventory`
  (`scripts/inventory.py`), `inventory/catalog.toml` (all 96 registered
  names, including the four optional ones), generated
  `inventory/LOCK_INVENTORY.md` and `lock_inventory.csv`, facts for
  darwin-arm64 and darwin-x86_64, README section, `tests/test_inventory.py`
  (8 tests; 102 pass). Checks section empty. Linux facts remain for the
  CXL host.
- **2026-11-23:** `TODO(label)` and `FIXME(cohort)`/`TODO(cohort)` comments
  added to the lock sources (comments only; table of tags under Phase 5).
- **2026-11-23:** software-lock store/load audit (Findings); no code changed.
- **2026-11-23:** benchmark critical section fence-free by default
  (`workload.cs_fence`, `--cs-fence`; `criticalSection(id, fence)`), README,
  one new test (103 pass). Plan restructured (Phases 2–4 inserted). arm64
  fence-free sweep of every lock started.
- **2026-11-28:** Phases 1–3 committed as `b6cd38a` (user's go-ahead; not
  pushed). Tigon: `480a703` (the B+-tree's version load made acquire) and
  `feb0882` (the lock sites) pushed to EIRNf/tigon `master`, pinned with
  `apps/tigon_db_bench/patches/0002-mutex-benchmark-lock-sites.patch` in
  `3cbcca9`; the harness below in the commit after it.
- **2026-11-28:** Tigon lock sites: `TIGON_LOCK_SITES` (latch, btree), the
  shim's `mutex_shim_register` and `registered` scope with per-site counters
  and `peak_live_threads`, `-F` in `with_lock.sh`, `tigon.sites` and
  `tigon.shim_fence` (`--tigon-sites`, `--tigon-shim-fence`), the
  `uninjected` pseudo-lock, `scripts/shim.py`, `inventory/fence_check.toml`,
  run.json `tigon_injection` and `shim_stats`, `experiments/tigon_tpcc.toml`
  and `experiments/suites/tigon_sites.toml`, README, 15 new tests (118
  pass). Verified on this Mac by a stress test of Tigon's latch and B+-tree
  headers under the shim; Tigon itself is built and run on the host.
- **2026-11-29:** Phase 3 fixes (uncommitted): the waiting filter's handoff
  as plain loads and stores with fences; `exp_spin`'s per-wait back-off;
  `mcs_local`, `halfnode`, `hopscotch_local` retired; `name()` strings;
  stale comments; the `futex` comment removed; inventory facts regenerated
  for darwin-arm64 and darwin-x86_64 (Checks empty); `inventory/fence_check.toml`
  records the re-check; 118 Python tests and the smoke test (90/90) pass.
- **2026-11-29:** Phase 3 fixes committed as `aa0b1b7` (user's go-ahead).
  Then (uncommitted): `SoftwareMutex` without state (`SleepSlot`,
  `BreachCheck`); `exp_ticket_lock.cpp`, `k42_lock.cpp`,
  `linear_lamport_elevator.cpp` removed; `futex` retired; the
  `tigon_baseline` pseudo-lock; Tigon's per-site contention counters and
  the B+-tree deallocator guard (Tigon patch 0003); `scripts/tigon_stats.py`
  (commits, aborts by cause, per-site contention per point: run.json
  `tigon_stats`, `tigon_stats.csv`); the network locks left out at the
  B+-tree site; `experiments/suites/tigon_cxl.toml`; `scripts/fence_check.sh`;
  the host session section; inventory regenerated (Checks empty). 124 Python
  tests, 10 C++ tests and the smoke test (90/90) pass; the stress test with
  deletes passed for 77 of 80 locks (the 3 hangs are network locks).
- **2026-11-29:** committed (user's go-ahead): Tigon `c52628e` (site
  counters, deallocator guard) pushed to EIRNf/tigon `master`, pinned with
  patch 0003 in `03fb1cc`; the rest in the commit after it; the branch
  pushed to `origin` (EIRNf/mutex_benchmark).
- **2026-11-30:** Linux CXL host session step 1 complete: Python
  dependencies installed, Meson and Tigon builds successful; patches 0001
  to 0003 already applied. Step 2 (host facts) is next.
- **2026-11-30:** Linux CXL host session step 2 complete: recorded CPU/NUMA
  topology, node memory/free memory and distances, kernel, governor, boost
  and SMT in Findings. Step 3 (tests and Linux x86-64 inventory) is next.
- **2026-11-30:** investigated the existing `tigon_cxl` failure before
  resuming any suite: kernel OOM logs confirm a node-0-bound DRAM run was
  killed; YCSB RMW's zero B-tree write counters are expected. The suite
  remains incomplete and was not resumed.
- **2026-11-30:** host step 3 attempted: 124 Python tests passed; the Meson
  suite had one 30 s smoke-test timeout at `lamport_sleeper`. Linux inventory
  generated 90 fact rows but 38 Checks, so its outputs were not committed;
  steps 4 onward are paused pending review of the test and inventory results.
- **2026-11-30:** host step 3 completed after the user-authorized
  `LamportSleeperLock` initialization fix and inventory analyzer corrections:
  126 Python tests and all 10 Meson tests pass; the 90-row Linux inventory
  has no Checks. Step 4 (x86 fence-free check) is next.
- **2026-11-30:** host step 4 attempted in tmux. The 540-row sweep's
  `unfenced_ticket` control passed as expected on x86, contrary to the
  step's acceptance criterion; other lock-level hangs are recorded in
  Findings. Awaiting a decision before step 5.
- **2026-11-30 (user decision):** keep step 4 informational and proceed.
- **2026-11-30:** host step 5 pinning smoke test completed: all 100 worker
  rows report pinning to compact CPUs 0–3 on NUMA node 0. Step 6 (Tigon check)
  is next.
- **2026-11-30:** host step 6 Tigon check completed: all four points and both
  sites recorded valid counters for ticket and `tigon_baseline`. Next is the
  short Tigon CXL screen; pause and ask before the full matrix.
- **2026-11-30:** the short Tigon CXL screen started in tmux but was
  interrupted by a node-0-local OOM during `dram/ycsb-uniform-sites-latch`.
  The suite did not complete; no full matrix was started. Pause before
  retrying the screen or starting the full matrix.
- **2026-11-30:** the memory follow-up estimated a conservative 4.83 GiB
  for the 32-worker YCSB value payload, MCS record locks and shim wrappers,
  exceeding node 0's 4,639 MB free at screen startup; process binding
  excluded node 1's 48,202 MB free. No benchmark was retried. Ask before
  changing the run's memory footprint or placement. Recorded in commit
  `83f5942`.
- **2026-11-30:** isolated the original MCS/32 YCSB point in tmux and
  reproduced the node-0 OOM. A one-second monitor captured node 0 falling to
  210 MB free; the kernel killed `bench_ycsb` at about 4.25 GiB anonymous RSS,
  and systemd marked the tmux-spawn scope failed with `oom-kill`, explaining
  the vanished pane and missing exit marker. No other screen points or the
  full matrix were run. Recorded in commit `e816180`.
- **2026-11-30:** ran the same MCS/32 YCSB point with process placement on
  CXL node 1. The selected child run completed with about 5.84 GiB RSS,
  1,600,032 shim lock claims, and positive Tigon latch counters; no OOM
  occurred. This isolates node-0 capacity as the failure cause and confirms
  that thread count affects both record count and per-lock MCS state, while
  keys per partition scale record count linearly. Only the single selected
  point was run; the full matrix remains paused. Recorded in commit `40f4c65`.
- **2026-11-30:** per the user's choice, capped the DRAM sweeps per workload
  (`sweep_max` in `tigon_cxl.toml`: YCSB 18, Payment 11, Mixed and NewOrder 4)
  from peak memory measured on the CXL node, and added the `sweep_max` suite
  key with a test and README text. The DRAM check was stopped after a node-0
  OOM caused by `tgrep` processes, so the caps are not yet confirmed end to
  end in DRAM; the earlier OOMs also killed the session's shell (adj 300)
  before the benchmark. Nothing else was run; the screen and full matrix
  remain paused.
  Recorded in commit `5409ac7`.
- **2026-11-30:** preflight before the user's suite run. The largest CXL
  point, `cxl/tpcc-neworder-sites-latch+btree` at 46 threads with
  linear_bl_elevator and `seconds = 3`, completed on node 1 with a 42.44 GiB
  peak (node 1 had about 47 GiB free; no OOM), so CXL's 46-thread points fit
  but with little margin for NewOrder. A test of `systemd-run --user --scope
  -p OOMPolicy=continue` showed that with the default policy a child's OOM
  kill takes the whole scope (parent shell and suite included) down, and with
  `continue` only the victim dies. The other `tgrep` user is another person's
  Copilot session, not ours. Evidence (gitignored): `data/footprint/runs/hi-tpcc-neworder`,
  `samples-hi.log`.
- **2026-11-30:** host DRAM runs plotted Tigon throughput as 0 for the
  fastest points (`tigon_baseline`, `uninjected`, some injected locks): the
  runner misread rates of 1e6 or more (Findings). Fixed in the runner, with
  `python -m scripts.tigon_stats repair` for recorded runs (uncommitted;
  127 tests pass; repair checked on container data). On 2026-11-29 the
  user found the suite's crash was the DRAM node running out of memory (one
  lock per latch; TPC-C inserts add latches without bound).
- **2026-12-01:** analysed the user's complete `tigon_cxl` suite (host,
  2026-11-30, `e09f79a`, DRAM capped by `sweep_max`): no lock beats Tigon's
  own synchronization at the latch; parity at the B+-tree with a possible
  robustness win at 42–46 threads on CXL ycsb-index; `burns_lamport`
  collapses on contended latches; the shim's stats-file path is truncated
  (Findings). No code changed.
- **2026-12-01:** injection-cost steps A and B (user's go-ahead), uncommitted:
  shim site paths `direct`, `inline`, `wrapper`, `auto`
  (`MUTEX_SHIM_SITE_PATH`, `with_lock.sh -P`), cheaper claims, per-thread
  claim and passthrough counters, `system`'s inner mutex no longer counted,
  `stats_file` `PATH_MAX`, `max_rss_kb` and `site_path` in the stats;
  `exp_spin` `trylock()`; `mutex_factory()` in bench_utils; recursive or
  errorcheck registered mutexes go through the wrapper, pshared/robust/PI
  ones are not claimed, a condition-variable wait on a direct or inline
  mutex stops the program. Harness: lock entries `<lock>@<path>`
  (`scripts/shim.py`), validated in config, passed by the runner, recorded
  in run.json (`site_path`, `site_path_taken`) and `tigon_stats.csv`
  (`shim_site_path`, `shim_max_rss_kb`); suite
  `experiments/suites/shim_paths.toml`. Tests: `registered_sites_victim`
  with 12 lock/path meson tests (23/23 pass on macOS arm64 and in the Linux
  x86-64 container), 150/150 stress runs of the direct and inline paths
  (10 locks, 8 threads, nested without a barrier), 135 Python tests; an
  end-to-end Tigon run in the container (8 lock entries, both sites) took
  the expected path on every point. Found: the wrapper's try deadlock
  (Findings).
- **2026-12-01:** committed and pushed steps A and B (`ee8d59f`). Analysed
  the user's `shim_paths` screen (host, 2026-12-02 UTC, 1 rep × 2 s):
  - CXL ycsb-uniform against `tigon_baseline`: inline `spin` 1.00 and
    `exp_spin` 0.99; direct 0.89; wrapper 0.77–0.80.
  - Lost DRAM points were node-0 OOM kills.
  (Findings.) No code changed.
- **2026-12-01:** fixed the wrapper's try deadlock and implemented step C (the
  user's go-ahead; committed and pushed at their request). The default site path stays `auto` (user: a
  lock that fits inline is injected inline).
  - *Wrapper:* the try claims the owner with a compare-and-swap; owner
    stores after acquiring are release stores.
  - *Step C, site path `colocated`:*
    - Shim: `mutex_shim_site_storage`, `mutex_shim_register_at`; the
      direct header gains the storage; stats `registered_colocated`,
      `colocated_bytes`, `colocated_spills`.
    - `lib/utils/lock_storage.hpp`; ALLOCATE/FREE as functions.
    - bench_utils `MutexKind` (`mutex_kind()`).
    - Tigon patch 0004 (`TwoPLMetadataInit`, `tigon_latch_init_at`,
      `tigon_sites::latch_storage`/`mutex_init_at`; left applied in the
      submodule's working tree, not committed to the fork).
    - Harness: `@colocated`; `tigon_stats.csv` columns
      `shim_registered_colocated` and `shim_colocated_bytes`; a warning
      when a colocated point co-located nothing.
    - Suite `experiments/suites/shim_colocated.toml`; README.
  - *Tests:*
    - Meson 30/30 on macOS arm64 and in the Linux x86-64 container (new:
      colocated for 5 locks, the default for 2, mcs wrapper; "bare" on
      every path).
    - 225/225 stress runs on arm64 (wrapper × 6 locks, colocated × 9; 15
      each, 8 threads, 50,000 iterations, bare).
    - 137 Python tests.
  - *Container Tigon runs (qemu; correctness only):*
    - YCSB through the harness, 4 threads, 8 lock entries: all complete,
      20,004 latches co-located per point, no spills.
    - TPC-C NewOrder run directly (the harness's 45 s timeout is too short
      for TPC-C loading under qemu, `tigon_baseline` included), `mcs` and
      `ticket` colocated: about 2.3M latches co-located, inserts included;
      3,988 latch-site mutexes without storage went direct; commits
      normal.
- **2026-12-02:** committed patch 0004 to the Tigon fork (`3b731d9`, pushed
  to EIRNf/tigon master) and pinned it here (`8350cb4`, pushed). Analysed the
  user's `shim_colocated` screen (Findings). No code changed.
- **2026-12-02:** `auto` resolves to colocated for locks that do not fit inline
  (shim, `scripts/shim.py`, README, `with_lock.sh`); the colocated warning now
  needs the latch site to have claimed something. `shim_paths.toml` and
  `shim_colocated.toml` name `@direct` explicitly where they meant direct.
  Bare lock names in `tigon_cxl.toml` and `tigon_sites.toml` now co-locate:
  `mcs` and `bakery` take 7-15% more memory than direct, which their DRAM caps
  did not assume. Meson 31/31 on macOS and Linux, 137 Python tests, a
  container YCSB run (bare `ticket`, `mcs` colocated; `exp_spin` inline).
  Wrote the native-try proposal (per-lock audit of all 93 locks: 62 fit
  without changing their design, 4 already have one; 5 need more work; 25
  cannot: `szymanski` and the 24 ticket-style counting-network locks) and the
  MCS/bakery layout techniques, as a Claude Doc (decisions log).
- **2026-12-02:** Stage A ready (user's request): suite
  `experiments/suites/lock_characterization.toml` (83 locks, 3 workloads, DRAM
  and CXL lock placement, threads 1-72 pinned compactly, ~14.5 h; the screen
  ~1.5 h); sweeps take explicit `values` (config, settings, runner, rundir,
  dataloader, plotter, suite `sweep_max`); run.json's host record adds the
  load average, CPU governor, boost and SMT state; new command
  `python -m scripts characterize` (Phase 7, first version) with
  `tests/test_characterize.py` (148 Python tests pass; the suite file is
  checked to cover every catalog lock but the 10 listed). End to end in the
  Linux container (no NUMA there, so without the environments): 12 locks x 3
  workloads x threads 1-8, all points written, characterize output complete.
- **2026-12-02:** analysed the CXL half of Stage A (Findings). `characterize`
  now scores over one thread per core and reports beyond-the-cores robustness
  separately (handoff locks are bimodal there), clips relative throughput and
  sets collapsed locks apart before grouping, and flags shared-state and
  barging locks (148 Python tests pass). Uncommitted.
- **2026-12-02:** pruning proposal from the Stage A CXL data (Findings): 25
  locks to keep, 23 + 29 to remove in two tiers, 16 for the user to decide.
  Nothing removed yet.
- **2026-12-02:** pruned the library from 93 to 46 registered locks (decisions
  log): 47 names removed, 17 source files deleted (`dijkstra_nonatomic_lock.cpp`
  became `dijkstra_lock.cpp`), `ring_ticket` renamed `anderson`, TODO(rework)
  on `clh` and the four hierarchical locks. `SpinLock` stays as a class (the
  CAS elevators' waker, `hard_spin`'s base). Updated: lock sets, shim inline
  locks, catalog, saved facts (removed rows dropped, the rename applied to the
  recorded rows, not re-measured), suites, tests, README; older comparison
  docs marked historical. Unused balancer policies and network variants remain
  as templates in `bitonic_networks.hpp` and the counting headers.
  `CHAMPIONS_SET` only lost removed names. Wait-policy plan written (Phase 4).
  Uncommitted.
- **2026-12-02:** compared the DRAM screen with the CXL half of Stage A
  (Findings). Rankings and behaviour flags agree; contended 8-12 threads is
  about 10% slower on CXL for locks whose state moved (suggestive); `clh`'s CXL
  collapse is its allocator; the uncontended RMW-free advantage is withdrawn.
  Removed a stray empty file (`lib/lock/SpinW`) an earlier survey command made.
- **2026-12-02:** inventory rerun after the pruning. Every kept lock's facts
  (atomic operations, fences, waiting, memory, shared state) are identical to
  the last recorded ones on arm64 and x86-64 macOS (Apple clang 17), except the
  `ring_ticket` -> `anderson` rename; Checks empty. Not rerun: Linux x86-64 with
  the host's GCC 15.2 (`facts/linux-x86_64.csv` keeps the host's rows). A
  container comparison (GCC 13.3, pre-prune commit against the current tree)
  shows the same facts but for `mcs`, whose release store was an out-of-line
  call before and is inlined now; **`lock()`/`unlock()` machine code differs for
  8 of 44 locks** (`hb_bitonic_cas`, `lw_periodic_cas`, `periodic_cas`,
  `seq_bitonic_cas`, `wf_bitonic_cas`, `mcs`, and `hclh`/`hmcs` with equal
  instruction counts). All locks compile in one translation unit
  (`bench_utils.cpp`), so removing some changes the compiler's inlining of the
  others: pre-prune and post-prune measurements of a lock are not the same
  binary. The tool itself was corrected: the shim's arena pointer
  `t_lock_storage` (`72847da`) was counted as `clh`'s shared state and, on
  macOS, as 24 B of every `ALLOCATE` lock's 1-thread memory.
- **2026-12-02:** committed the pruning as `dfdc0f4` (pushed with this audit) and tagged the
  commit before it `pre-prune-2026-12-02` (`8c7dda6`, 93 locks). Audited every
  completed step of this plan against the repo and the data: Status and Next
  rewritten, stale lines fixed, claims answered where Stage A can, category
  review in Findings. Evidence: 8,660 Stage A runs all with 0.5 s warmup,
  fence-free critical sections, pinned (167,006 threads, all ended on their
  assigned CPU), 55 failures, all timeouts; `rmw_free` (16 locks) agrees with the
  facts on all three platforms; no `std::atomic` in the consolidated software
  locks, no `FENCE()`, no `BnWakerLock`. The min benchmark still fences its
  critical section. Fence-free check rerun on arm64, 44 locks x 2 modes x
  2/4/8 threads x 5 runs of 0.3 s (macOS build; `nsync` and `umwait` are not
  built): lock-level failures `lamport_sleeper` 15/15, `yang_sleeper` 15/15,
  `dijkstra_nonatomic_sleeper` 10/15 (4 and 8 threads), hangs `hbo` 4/15, the
  controls `null` and `unfenced_ticket` 15/15; every other lock passes every
  run. No new `[[checks]]` entry was added to `inventory/fence_check.toml`.
- **2026-12-02:** pushed the pruning, its audit (`3acd57f`) and the tag. Then
  applied the category changes (Findings) and corrected figures that audit had
  published: the elevator and `wf_bitonic_bakery` ranges, the lower end of
  `wf_bitonic_cas` over `ticket`, the upper end of `hb`/`seq`, `hclh`'s median.
  No conclusion changes; the adjusted Rand indices are now also given for the
  kept locks only. Python tests 150/150 on macOS.
- **2026-12-02:** removed the critical-section fences from the min and grouped
  benchmarks (`8fe8a56`). macOS arm64, unpinned, old and new interleaved,
  3 runs of 0.2 s, 41 locks (the controls `null`, `broken`, `unfenced_ticket`
  left out): no failure or hang in either. New/old throughput, geometric mean:
  min 1.08; grouped (1 group) 1.13, 1.11, 1.15 at 2, 4, 8 threads, with single
  locks from 0.63 to 3.24 at 4-8 threads (this Mac's noise). **Min and
  grouped throughput from before this change is not comparable with later
  runs**, and unlike max runs, neither their titles nor run.json say which side
  a run is on: use the commit in run.json. Grouped still catches `null` in 10
  of 10 runs at 2, 4 and 8 threads, old and new.
  Fence-free check (max) rerun on the three sleepers, 15 runs per mode,
  lock-level / thread-level failures: `lamport_sleeper` 15 / 15,
  `yang_sleeper` 15 / 11, `dijkstra_nonatomic_sleeper` 12 / 12; with
  `--cs-fence` 0 / 0 for all three, so they are missing fences, not broken
  protocols. Control `unfenced_ticket` 15 / 5. Grouped passed all three, which
  shows it cannot see this class of bug. Python tests 150/150, Meson 31/31.
- **2026-12-02:** added the missing fences to `lamport_sleeper`,
  `dijkstra_nonatomic_sleeper` and `yang_sleeper` (user), as in the
  locks they copy: `StoreFence` between `b[i]` and `x`, the slow path's reads in
  order (Lamport); the entry protocol's reads in order and a full fence after the
  ack (Yang); acquire at the end of `lock()`, release at the start of `unlock()`
  (all three). arm64 lock-level failures before, then after: 42 of 45, then 0 of
  45 (thread-level 38 of 45, then 0 of 45), control `unfenced_ticket` 15 of 15
  lock-level both times. Then 432 runs at 1-24 threads (1, 2, 3, 5, 6, 7, 12, 16,
  24; both modes; 8 each) and 48 lock-level runs on pre-scribbled malloc memory:
  no failure or hang. No throughput cost could be measured: the old binaries
  mostly fail, and the unchanged `ticket` itself read 0.72-0.98. `[[checks]]`
  entry added, so the Tigon harness no longer adds the shim's fences to these
  three. Inventory rerun for arm64 and x86-64 macOS: fence counts changed for
  these three only; on x86-64 just one, `yang_sleeper`'s `lock()` 3 -> 4. The
  host's `facts/linux-x86_64.csv` still has the old `yang_sleeper` row: rerun
  `inventory` there. **Not fixed (not fences):** `yang_sleeper`'s semaphores are
  malloc'd and never constructed, its slots not zeroed, and `unlock()` can post
  a semaphore that already has a permit; `SleepSlot::wake()` can do the same when
  two threads call it at once; `dijkstra_nonatomic_sleeper` does not re-check the
  turn after taking it. `hbo`'s hang explained (Findings), fixed in the next
  entry. `build/` was configured by an older Meson, so `meson compile` (and
  `inventory` without `--no-build`) refuses it until `meson setup --reconfigure
  build`; `ninja -C build` works.
- **2026-12-02:** applied the `hbo` fix (user). Repo build, arm64:
  fence-free check 0 failures and 0 hangs in 30 runs (control `unfenced_ticket`
  15 of 15 lock-level), 220 of 220 stress runs (1-24 threads, both modes, 10
  each), one-release test 9 of 9 settings. `[[checks]]` entry added, so the
  Tigon harness runs `hbo` without the shim's fences. **`hbo` numbers from before
  this change (Stage A included) are the old code's.** `TODO(fix)` written in
  `yang_sleeper_lock.cpp` (comment only).
- **2026-12-02:** committed and pushed at the user's request: the benchmark
  fences (`8fe8a56`), then the sleeper fences and the `hbo` fix with this entry.
  The user was already running benchmarks from the earlier code at that point.
  **Those runs have the old `hbo`, `lamport_sleeper`,
  `dijkstra_nonatomic_sleeper` and `yang_sleeper`**: rerun those four from this
  commit before using their numbers (every lock shares one translation unit, so
  others may also compile slightly differently). Do not pull on the host until
  the suite ends: it builds once at the start, but each child run starts fresh
  Python and records the commit checked out at that moment, so run.json would
  name the new commit for the old binary.
- **2026-12-02:** the library compared with three others by reading their
  sources (user's request): concurrent-locking (`cd94a79`), LiTL (`916469c`) and
  libslock (`3d81d2e`). Result in `LOCK_LIBRARY_COMPARISON.md`: which of their
  files match each of our 46 locks (19 same, 9 variants, 7 related, 1 by name
  only, 10 none), with divergences; the locks we lack, by our families; the
  categories they would add. No lock code, catalog entry or set changed
  (committed with the next entry).
- **2026-12-03:** `clh`, `hclh` and `anderson` rewritten from the reference
  implementations, `ttas` added (user's request; committed and pushed with this entry).
  47 registered names.
  - *`clh`* (libslock, LiTL `clh.c`): a thread takes over its predecessor's node at
    unlock; nodes, tail and per-thread entries in one `ALLOCATE` region. No
    allocation per acquisition, no static state.
  - *`hclh`* (libslock `hclh.c`): the real algorithm, see the Findings entry. All
    state in one `ALLOCATE` region. The cluster is thread id / 8
    (`HCLH_THREADS_PER_CLUSTER`), still `TODO(topology)`; it must not change for a
    thread, or the lock can deadlock.
  - *`anderson`* (libslock `alock.c`, LiTL `alockepfl.c`): slot kept per thread and
    per lock, flag cleared at unlock, acquire/release instead of three full fences.
  - *`ttas`* (LiTL `ttas.c`): no back-off, spin hint, never yields. In the Stage A
    suite (42 locks), in no set.
  - *Checks.* HCLH's protocol model-checked exhaustively (sequential consistency,
    every split tried of up to 4 threads into up to 3 clusters): mutual exclusion, no
    deadlock, every thread can always still get in; three broken variants (no
    cluster test, batch tail not marked, a thread changing cluster) are caught.
    macOS arm64: ThreadSanitizer, address and undefined-behaviour sanitizers clean
    with two instances held at once, cluster sizes 1, 2, 3, 8 (a `clh` with a relaxed
    grant read is reported); fence-free check clean, lock-level and thread-level,
    2/4/8/16 threads, 5 runs of 0.3 s (`unfenced_ticket` fails 15 of 15 lock-level):
    `[[checks]]` entry added. Meson 37 of 37 in a fresh build folder, with 6 new
    registered-site tests; the 4 for `clh` and `anderson` fail or hang on the old
    code. Linux x86-64 in a container (GCC 13.3, emulated): builds, with
    `-Dhardware_cxl` too; smoke runs pass in the DRAM build. **Not run: CXL memory,
    the host.**
  - *Throughput, old -> new, macOS arm64, unpinned, busy machine (load 5-16), thread-level,
    median of 7 interleaved runs of 0.5 s; at 1-4 threads the unchanged locks move by at
    most 5%:* `clh` x1.31, 1.64, 1.53 at 1, 2, 4 threads; `hclh` x1.25, 1.37, 1.32;
    `anderson` x0.96, 1.14, 1.15. At 8 and 16 threads unchanged locks move by up to
    38%, so only `hclh`'s fall stands out (x0.51 and 0.36; x0.69 and 0.95 in an
    earlier run): the old one was fast there by starving threads. Its Jain index at 16
    threads goes from 0.25 to 1.00, slowest/fastest thread from 0.000 to 0.999.
    `ttas` against `hard_spin`: 21.4 and 15.6 M/s at 2 threads, 17.3 and 7.7 at 4, 6.3 and
    2.5 at 8; it is less fair than `hard_spin` at 2, 4 and 8 (Jain 0.87, 0.50, 0.68).
  - *Consequences.* Earlier `clh`, `hclh` and `anderson` (`ring_ticket`) numbers,
    Stage A included, are the old code's; `behaviour_groups.csv` still holds them.
    No registered lock shares state between instances now, so the Tigon harness
    accepts `clh` and `anderson` (never run in Tigon yet). Memory at 64 threads:
    `anderson` 8.2 -> 12.4 KB, `hclh` 3.7 -> 8.9 KB, `clh` 8.4 KB.
  - *Also changed.* `HMCS_lock.cpp` includes `<cassert>` and `<set>` itself (it got them
    through the old `HCLH_lock.cpp`). The inventory describes a lock the host's facts
    lack from another platform; the host's stale rows of the three rewritten locks were
    removed from `facts/linux-x86_64.csv`: rerun `python -m scripts inventory` there.
- **2026-12-03:** read the first full Stage A run on the pruned library
  (`data/20261203T015739701249-lock_characterization`; Findings). CXL contended and
  light contradict the 2026-12-02 run from 12 threads up because CPUs 8 and 10 were
  taken by something else from about 07:08Z; DRAM and CXL roof (repetitions 0-1, up to
  32 threads) reproduce. No code changed. The user reruns on the current locks.
- **2026-12-03:** plan for matching our locks to the reference implementations where the
  algorithm is the same, `LOCK_ALIGNMENT_PLAN.md` (user's request; a plan only, no lock
  code changed, nothing measured for speed). Seen while writing it (GCC 13.3, x86-64,
  `-O3`, in a container): `mcs` runs 3 `xchg` in a contended `lock()` where 1 is needed,
  because its `next` accesses are seq_cst; `ticket` releases with a locked add;
  `cohortPTicket` runs 2 locked instructions in `lock()` and 1 in `unlock()`; `hmcs`
  queue nodes are 32 B apart in the heap, two to a cache line; in the DRAM build
  `ticket`'s counters share a line with the lock object's pointers. Steps R0 to R7, about
  12.5 h of host time; waiting for the user's decisions (its section 7).
- **2026-12-03:** lock variants built (R0 to R6 of `LOCK_ALIGNMENT_PLAN.md`; user: "please begin preparation
  and reference ports"): `lib/lock/variants/` behind `-Dinc_variants` (13 ports of LiTL and libslock, and
  variants of our own locks, with L3 caches as clusters and `mcs+localnodes`, the CXL question), `scripts/variants.py`
  (the adoption rule), `tests/models/tso_models.py`, `apps/host_facts`, and two suites. No existing lock
  changed; the normal build registers the same 45 locks. 162 unit tests and the meson tests pass on both builds. The
  Mac screen is in Findings. Not run anywhere: the `mbind` of `mcs+localnodes`, real L3 clusters. The
  container lacks `pkg-config`, so `-Dhardware_cxl` links there only with a stand-in (the committed code fails the same way).
- **2026-12-03:** read the second full Stage A run on the pruned library
  (`data/20261203T100503573411-lock_characterization`, `1422c81`; Findings). Usable at 1-32
  threads in both environments: five short disturbances, each in one repetition. It matches
  the 2026-12-02 CXL run (0.93-1.02), so the first run's CXL collapse was the host. First host
  data for the rewritten `clh` (fixed on CXL), `hclh` (fair now), `anderson` and `ttas`. Champion
  proposal in Findings, not applied. No code changed.
- **2026-12-03:** `CHAMPIONS_SET` rebuilt as the user decided (decisions log): `anderson`, `hmcs` and
  `yang` in, `hclh` and `tree_lamport_elevator` out (`scripts/constants.py`).
- **2026-12-03:** second host (Xeon 6787P, one socket with sub-NUMA clustering, CXL node 2
  of 8 GB). `scatter` pinning alternated sockets, so on one socket it equalled `compact`:
  it now alternates NUMA nodes (sockets first, then each socket's sub-NUMA clusters), and
  `compact` fills one node before the next even when core numbers interleave nodes
  (`scripts/topology.py`, tests, README; unchanged on one-node hosts like the first).
  `experiments/suites/xeon6_smoke.toml`: every lock of the champions and paper sets on
  nodes 0, 1 and 2, compact and scatter, and each planned Tigon scenario once.
  Pushed earlier today: `b78a27a` (lock variants), `ef18632` (champions, behaviour groups).
- **2026-12-04:** the second host's smoke suite and node-alternating `scatter` pushed as
  `055fbb3`. Hierarchical locks on real NUMA nodes (`hmcs`, `hclh`, `cohortPTicket`, `hbo`, the
  two LiTL ports; `lib/lock/cluster_map.hpp`), their state in `ALLOCATE` regions, and
  `workload.cs_lines` in the max benchmark; macOS inventory rerun for the four locks; smoke
  suite gained `shared-lines16-pin-scatter` (16 lines, 2/42/86 threads, nodes 0 and 2).
  Mac checks in the decisions log.
- **2026-12-04:** the lock change above is pushed as `905d38a` (only the move of
  `cluster_map.hpp`, a failed `git add`; does not build alone) and `1a78fd5` (the change). Xeon 6
  host: Tigon's build needed the Boost headers in the micromamba compiler's environment (README
  and host setup now list `libboost-dev`, `pkg-config`; uncommitted). Preflight run passed every
  check (Findings, 2026-12-04); the full smoke suite is next.
- **2026-12-04:** Xeon 6 smoke suite complete (29 runs, clock not set); results read into
  Findings (2026-12-04). Next: decide the full suites with the user.
- **2026-12-04:** the Xeon 6 full suite written (`experiments/suites/xeon6_full.toml`, 17967
  executions, about 14.4 h of benchmark time; uncommitted until the commit below). New for it:
  the max benchmark's many-locks mode (`--lock-count K`, `workload.lock_count`: K locks in one
  `ALLOCATE` table, each with its data line, a random one per acquisition; table capped by
  `MUTEX_BENCH_TABLE_MAX_MB`, exit 3 over it), checked on the Mac (42 locks, ASan/UBSan clean,
  `unfenced_ticket` loses updates as it should); `memory.placement = "interleave"` with
  `memory.nodes` (`numactl --interleave`); suite run keys for `values` sweeps fixed (they read
  `csNone-Nonens`). Python tests pass. Found the lock state outside `ALLOCATE` (Findings); the
  user added the TODO to standardize allocation across all the locks (Phase 3).
