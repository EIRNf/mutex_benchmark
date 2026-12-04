# Matching our locks to the reference implementations: plan

Written 2026-12-03 at the user's request. **Status, same day: R0 to R6 are built as variants and
screened on the Mac (section 8). No existing lock has changed.** Next is the one large host run,
`experiments/suites/lock_variants.toml` (its header has the steps), then R7 with the user.

`LOCK_LIBRARY_COMPARISON.md` says which of our locks have the same algorithm as a lock in
concurrent-locking (CL below), LiTL or libslock. This plan covers those locks: which choices
differ, which of them probably cost us performance, and how to test each one before changing
anything. A lock changes only if the reference's choice is measurably faster.

It extends Phase 4 (wait policies) of `LOCK_PERFORMANCE_PLAN.md`, which stays the record of
progress, findings and decisions.

How I know each claim is marked:
**[code]** locked instructions in our compiled code (GCC 13.3, x86-64, `-O3`);
**[layout]** addresses printed by a probe of our lock classes (glibc, x86-64, DRAM build, 8 threads;
heap neighbours depend on what the process allocated before);
**[source]** read in both sources;
**[guess]** an expectation to test. Effect sizes are measured only in section 8, on the Mac.

## 1. What differs, most promising first

| # | Lock | What ours does | What the reference does | Known from | CXL may differ |
|---|---|---|---|---|---|
| 1 | `mcs` | All `next` accesses are seq_cst, so a contended `lock()` runs 3 `xchg` (2 when uncontended) | 1 `xchg` and plain stores (LiTL `mcs`, CL). libslock adds one barrier | [code] | a little: the extra `xchg` on the predecessor's node waits for a CXL-homed line |
| 2 | `hmcs` | Queue nodes are 16 B from plain `new`: two threads' nodes share a cache line, so waiters disturb each other. A level's tail, node and parent pointer share a line too | LiTL gives every node its own lines, apart from the tail | [layout] | **yes**: the nodes are not in `ALLOCATE` memory, so "CXL" results have them in DRAM |
| 3 | `ticket` | `unlock()` is a locked add | plain store: only the holder writes `serving` | [code] | yes |
| 4 | `ticket` | The two counters share a line with each other and, in the DRAM build, with the lock object's own pointers | LiTL, libslock: both counters on one line of their own. CL: one line each | [layout] | **yes**: the CXL build gives the region its own page, so half of this exists only in DRAM |
| 5 | `yang` | 5 full fences per tree level in `lock()` and 2 in `unlock()`, uncontended (5 levels at 24 threads: 35) | 1 and 1 per level (10) | [source] | little: fences touch no shared memory |
| 6 | spin family | Five hand-written loops with different waiting | one loop shape with options | [source] | **yes**: the best back-off depends on the line transfer time |
| 7 | `cohortPTicket` | 2 locked instructions in `lock()` and 1 in `unlock()`, every time. The visitor counter and the local grant are RMW although only the holder writes them | 1 in `lock()` on a local hand-off, 2 otherwise; 0 in `unlock()` | [code] + [source] | **yes**: not in `ALLOCATE` memory either |
| 8 | `lamport` | `x`, `y` and `fast` on one line; every `unlock()` also writes `fast` | `x` and `y` on separate lines, no `fast` | [source] | yes |
| 9 | `bakery` | one line per thread, so a scan reads N lines | packed, 8 threads to a line | [source] | **yes**: it was about 0.7x on CXL in Stage A; the N-line scan is my suspect [guess] |
| 10 | `knuth`, `szymanski` | one extra shared store: `turn` on every entry (`knuth`); flag value 3 after waiting for the door (`szymanski`, only when it waited). `szymanski` yields on every failed check | no extra store, pause only | [source] | little |

**Already matched, only to be checked:** `clh`, `anderson`, `hclh` (rewritten 2026-12-03) and
`ttas` (written from LiTL). **No relevant difference:** `cpp_std`, `peterson`.

**Do not copy: the elevators' missing exit fence.** CL has no full fence in its exit path. Ours
has one in `unlock()`, and it looks like a free saving. But CL's Burns-Lamport and Lamport builds
release the waker lock with a plain store. Without a fence between that store and the exit scan,
a thread can see the waker lock still taken while the scan misses that thread. It would then
wait with no leader until someone else arrives. This is my reading, not a proof: model-check
it first. The packing (they keep `apply` and `flag` in one padded struct, we pack the waiting
flags) can be tested on its own.

## 2. When a lock changes

Each changed choice is a **candidate**: our lock with only that choice switched. Candidates and
the current lock are measured in the same binary, with locks interleaved.

1. **Correct.** It passes every correctness step in section 5.
2. **Faster.** In `contended` or `light`, in at least one environment, at two neighbouring
   thread counts: all 5 repetitions are above all 5 of the current lock, and the median is at
   least 5% higher. The result repeats in the separate confirmation run.
3. **Not slower elsewhere.** No point in either environment where all 5 repetitions are below
   the current lock's by more than 3%, including 1 thread.
4. **Not less fair.** For FIFO locks, Jain's index and the slowest thread's share drop by at most
   0.02. For spin locks fairness is reported, not gated; a gain that comes with more
   reacquisitions by the last holder is not a gain.

**A tie keeps our code.** If a candidate wins in DRAM and loses on CXL (or the reverse), it
becomes an option, not the default, and the user decides. `roof` is reported but does not
count for spin locks: the last holder took the lock back in 98-100% of acquisitions there.

The thresholds (5%, 3%, 0.02) are my proposal.

## 3. Steps

Every step ends with a result in `LOCK_PERFORMANCE_PLAN.md`, then a decision by the user.
Section 6 has the machine time.

### R0. Preparation

- [ ] The Stage A rerun on current code (the user is running it) is the wider baseline. The
      variants suite carries its own base locks, so it does not wait for this.
- [x] The two waiting calls, `busy()` and `lost()`: in `lib/lock/variants/tas_family.hpp`.
      `wait_policy.hpp` is unchanged, because nothing there would use them yet; they move when
      Phase 4's W0 starts.
- [x] `-Dinc_variants`, registry `lib/lock/variants/registry.hpp`. `scripts/builder.py` adds the flag and
      the folder (`build-variants`, `build-hardware_cxl-variants`) when a selected name has a `+` or
      starts with `ref_`. `+` works in suite files, file names and tables. The normal build has the
      same 45 locks as before.
- [x] `apps/host_facts` prints how long a spin hint and a NOP take, and the L3 clusters. To be run on
      the host with the suite.
- [x] `python -m scripts variants SUITE_DIR` applies section 2 (`scripts/variants.py`).
- [x] Store-buffer model checker, `tests/models/tso_models.py`.

### R1. Are the references faster at all?

**Built** (13 ports, `reference_ports.hpp`), screened on the Mac.

Add the references' own code as adapters under the same flag, and run it in our harness.
This answers the condition directly, before any of our locks is touched.

| Family | Ported | Against ours |
|---|---|---|
| spin | LiTL `spinlock`, `backoff`; libslock `spinlock`, `ttas` | `hard_spin`, `ttas`, `exp_spin`, `cxl_fast_exp` |
| ticket | LiTL `ticket`, `partitioned`; libslock `ticket` | `ticket` |
| array | libslock `alock` | `anderson` |
| queue | LiTL `mcs`, `clh`; libslock `mcs` | `mcs`, `clh` |
| hierarchical | LiTL `hmcs`, `cptltkt` | `hmcs`, `cohortPTicket` |

- The adapters take memory from `ALLOCATE` and align it themselves, so `placement = locks`
  works for them. The lock code stays theirs, with their orderings, waiting and padding.
- LiTL and libslock code is x86-only, so the ports use `std::atomic` with acquire loads and release
  stores: the same instructions on x86, and correct on arm64, where they were tested. They are
  measuring controls, not library locks.
- LiTL and libslock are MIT-licensed: keep their notices. **I found no licence in
  concurrent-locking**, so its code is not copied. We write its variants from the papers, or ask
  the authors. It can still run unmodified in its own harness.
- If a port does not beat our lock, the candidates for that lock still run when section 1 has
  **[code]** or **[layout]** evidence: a port can lose for an unrelated reason, such as its
  waiting. Otherwise that lock is finished.

### R2. One spin lock, with options

```cpp
template <class Test, class Take, class BackOff, class Place>
class BasicTasLock : public virtual SoftwareMutex {
    void lock(size_t tid) override {
        BackOff wait;
        for (;;) {
            if constexpr (Test::kReadFirst)                          // TTAS
                while (flag().load(std::memory_order_relaxed)) wait.busy();
            if (Take::take(flag())) return;                          // acquire
            wait.lost();
        }
    }
    void unlock(size_t) override { flag().store(false, std::memory_order_release); }
};
```

(Sketch. A back-off that keeps its limit per thread, as libslock's does, also needs `tid`.)

| Option | Values |
|---|---|
| `Test` | exchange directly (TAS); read first (TTAS) |
| `Take` | exchange; CAS; weak CAS |
| `BackOff` | none; hint; hint + yield every K; yield; exponential with start, cap, and what happens at the cap (hold, restart, yield); random under a doubling limit |
| `Place` | in the lock object; on its own line in an `ALLOCATE` region |

Each existing lock becomes a preset and keeps its name:

| Preset | Test | Take | When it waits | Place |
|---|---|---|---|---|
| `hard_spin` | TAS | exchange | never | object |
| `ttas` | TTAS | exchange | hint in `busy` | object |
| `exp_spin` | TAS | exchange | busy loop of 1 to 64 iterations, then yield every time | object |
| `cxl_fast_exp` | TAS | exchange | hint, yield every 64 | own region |
| `SpinLock` (waker of the `cas` elevators) | TAS | exchange | yield every time | object |
| *LiTL `spinlock`* | TAS | CAS, also to release | hint | own line |
| *LiTL `backoff`* | TTAS | exchange | `busy`: 512 pauses, doubling to about 1 M, held | own line |
| *libslock `ttas`* | TTAS | exchange | `lost`: random, limit doubles to 1,000 cycles and is kept between acquisitions | own line |
| *CL `SpinLock.h`* | TTAS | weak CAS | both: 64 pauses, doubling to 65,536, then back to 64 | own line |

`exp_spin` is therefore not really exponential back-off: after 7 short waits it is test-and-set
plus `sched_yield`. `wait_spin` stays with Phase 4 (it blocks). `umwait` cannot run on this CPU.
`hbo` is a cluster lock and stays separate.

- [x] **The template reproduces today's locks** (GCC 13.3, x86-64, `-O3`): `hard_spin` identical;
      `exp_spin` one swapped compare; `ttas` same length, other registers; `cxl_fast_exp` one
      pointer load fewer per attempt. Moving the real locks onto it is R7.
- [ ] `trylock()` stays available, and `exp_spin` must still fit inside a `pthread_mutex_t`
      for the shim's `inline` path (so no own-line placement there).
- [x] **The sweep** (built): {TAS, TTAS} x cap {250 ns, 1, 4, 16 us}; and one at a time: random
      back-off, weak CAS, own line (for TAS and TTAS), `prefetchw` before the read.
- [ ] Pick by section 2: a better default for `exp_spin`, or a new preset.

**Side effect:** `hard_spin` is about 1.25x *faster* on CXL at 8 threads, unexplained. Its DRAM
object is a 32 B heap block that can share its line with neighbours; on CXL it has its own
page. If `hard_spin+ownline` closes the gap, that was the reason.

### R3. Ticket

| Candidate | Change | From |
|---|---|---|
| `ticket+store` | release with a plain store of `serving + 1` | all three |
| `ticket+line` | both counters on one line of their own | LiTL, libslock |
| `ticket+split` | each counter on its own line | CL |
| `ticket+32` | 32-bit counters in one 64-bit word; also allows a real try-lock by CAS (native try-lock proposal) | LiTL, libslock |
| `ticket+prop` (3 settings) | wait in proportion to the distance from the front | libslock |
| `ticket+noyield` | spin hint only | LiTL, CL |

Expected [guess]: `+store` helps at every contention level; `+split` helps when arrivals keep
interrupting the waiters; proportional back-off matters most at high thread counts.

`partitioned` (LiTL) and the ticket lock with a waiting array (CL; from the paper) are
**different locks**, not fixes to `ticket`. The first is in R1; the second only if the user wants it.

### R4. MCS

| Candidate | Change | From |
|---|---|---|
| `mcs+relaxed` | `next`: relaxed or release stores, acquire loads; release CAS | LiTL, CL |
| `mcs+once` | `unlock()` reads `next` once when a successor is linked (ours: three times) | CL, libslock |
| `mcs+flagfirst` | set `locked` before the exchange (ours sets it after, as libslock does) | LiTL, CL default |
| `mcs+twolines` | `next` and `locked` on separate lines, so a successor linking in does not disturb our spinning | LiTL |
| `mcs+hint` | spin hint only, no yield | LiTL, CL |
| `mcs+yield20us`, `+yield100us` | yield after a time, not after 1024 hints (added after the Mac screen; also for `ticket`) | ours |
| `mcs+lean` | `+relaxed` and `+once` together | |
| `mcs+prefetchw` | `prefetchw` and 24 pauses per check | libslock (Opteron build), LiTL `mcsepfl` |
| `mcs+localnodes` | queue nodes in DRAM, only the tail in the lock's region | CL (stack), LiTL, libslock (heap) |

`+relaxed` comes first: it is the clearest waste found. Its orderings need care on arm64:
the successor's store to our `next` must be a release and our read of it in `unlock()` an acquire,
so that our `locked = false` comes after the successor's own `locked = true`.

`+localnodes` is the **most important CXL question in this plan**; see section 4. It resembles
`mcs_local`, retired 2026-11-29 because it failed fence-free and shared state between
instances. This version has neither problem. It is documented in the README and in `mcs_family.hpp`.

**Other MCS variants are separate locks**, only if the user wants them: the swap-only release
(MCS paper, Fig. 7), K42, MCSH, and LiTL's Malthusian lock.

### R5. Hierarchical: `hmcs` and `cohortPTicket`

- [x] `hmcs+pad`: one line per queue node, and separate lines for the tail and the node of each
      level. Worth testing even though the hierarchy itself cannot be judged here.
- [x] `hmcs+region`, `cohortPTicket+region`: state in `ALLOCATE` memory. Required before any CXL
      number for these two means anything (part of their `TODO(rework)`), so the "faster" rule
      of section 2 does not apply to this change; correctness does.
- [x] `cohortPTicket+plain`: plain stores for the visitor counter and the local grant.
- [x] `cohortPTicket+100`: 100 local hand-offs (LiTL) instead of 64.
- [x] L3 caches as clusters (user, 2026-12-03: try it): `hmcs+l3` (one leaf per L3 under the root),
  `hmcs+l3x100`, `cohortPTicket+l3`, `+l3plain`, `hclh+l3`, `hbo+l3`, and the two ports.
  `cluster_map.hpp` reads the caches from sysfs; a thread's cluster is fixed at its first `lock()`,
  so pin threads. On the Mac the clusters are groups of 4 thread ids, not caches.
- **2026-12-04 (user):** the registered `hmcs`, `cohortPTicket`, `hclh` and `hbo` now take NUMA
  nodes as clusters and keep their state in `ALLOCATE` memory (the screened `+region` layouts;
  section 2 exempted that change from the speed rule). So `hmcs+pad`, `+region`, `cohortPTicket+plain`
  and `+100` compare with the locks as they were (their `Now` choices keep the old shape), and
  `+l3` differs from today's registered locks mainly in the kind of cluster. The two ports
  (`ref_litl_hmcs`, `ref_litl_cptltkt`) take NUMA nodes too, as LiTL does. The user left the
  `+l3` variants out of the second host's runs (2026-12-03). `cluster_map.hpp` moved to
  `lib/lock/`.

### R6. Software locks (plain loads and stores only)

**Built.** Same steps, with CL as the only reference, written from the papers. Locks here must pass the fence-free check on arm64.

| Candidate | Change | Extra check |
|---|---|---|
| `yang+fences` | per level, one full fence in `lock()` and one in `unlock()`, as in CL; the others become `StoreFence`, `AcquireFence` or `ReleaseFence`, free on x86 | model checked. `yang+onefence` also drops the fence after acknowledging a rival. This is also Phase 3's open "trim full fences" item |
| `lamport+nofast`, `lamport+split` | without the `fast` and `held` flags of the try-lock; that, and `x` and `y` on separate lines | none |
| `bakery+packed` | packed entries, as in CL | none; expect a trade: cheaper scans, more false sharing |
| `knuth+noturn` | no `turn` store on entry | CL has the line commented out; check fairness |
| `szymanski+2to4` | skip flag value 3 | model checked |
| `linear_bl_elevator+struct` | waiting flag and grant in one padded struct | none; **the exit fence stays** |

`szymanski`'s yielding is Phase 4's question, not a candidate here.

### R7. Adopt

- [ ] One commit per adopted change. The old version stays as `<lock>+old` under the build flag
      until the next Stage A, so a regression can be bisected in one binary.
- [ ] Update the catalog, the inventory, `LOCK_LIBRARY_COMPARISON.md` and `LOCK_PERFORMANCE_PLAN.md`.
- [ ] Compare the normal builds before and after, alternating them. All locks share one
      translation unit, so editing one can change another's compiled code (8 of 44 did at the pruning).
- [ ] Rerun the Tigon suites for the changed locks in its set (`exp_spin`, `ticket`, `mcs`,
      `cxl_fast_exp`).

## 4. Where CXL memory may give very different results

Scope: one host with a CXL memory expander (node 1 has memory and no CPUs). Every candidate is
measured in both environments, and a default must pass section 2 in both.

| What | Why CXL may differ | What the plan does |
|---|---|---|
| **Where queue nodes live** (`mcs`, `clh`, `hclh`; `hmcs` after `+region`) | Our nodes are in the lock's region, so on CXL. The references keep them in thread memory, so in DRAM. A hand-off then moves a DRAM line, not a CXL one | `mcs+localnodes`; if it wins clearly on CXL, repeat for `clh`. **Only valid within one host:** threads on another host cannot reach DRAM nodes |
| **Memory allocated per acquisition** | `mmap` and `mbind` per call: the old `clh` ran at about 0.1 M/s on CXL and normally in DRAM | no candidate or port may allocate in `lock()` |
| **State outside `ALLOCATE`** (`hmcs`, `cohortPTicket`) | it stays in DRAM, so a "CXL" result measures DRAM | `+region` before any CXL conclusion |
| **Cache-line layout** | The CXL build puts each region on its own page; the DRAM build uses `malloc`, which can share a line with a neighbour. Alignment fixes can help DRAM only | a DRAM gain with no CXL change is expected, not a contradiction |
| **Back-off constants** | the best delay follows the line transfer time, which can be longer on CXL | set in ns, swept in both environments, never carried over |
| **Everyone polling one line** (`ticket`, TAS, TTAS) | each release makes every waiter re-read it, and some reads may go to the CXL device [guess] | `+prop`, TTAS and `partitioned` are tested for this |
| **Read scans** (`bakery`, elevators) | N lines per scan, possibly from the device | `bakery+packed` |
| **`prefetchw`** | asks for exclusive ownership of a line that may be slow to get | tested separately, never bundled |
| **Kernel waiting** | unlikely to exist on the target; a futex cannot wake another host | not used; `park` stays a Phase 4 question |
| **Memory shared by several hosts** | atomic RMW, and even plain loads and stores, need coherence across hosts, which is not guaranteed | this plan's results do not carry over |

The alignment candidates are changes to the locks' own code, as the references do it. They are
not a layout or placement control environment, which the user ruled out.

## 5. Testing each candidate

In this order. A failure stops the candidate.

1. **Build and unit tests:** `ninja -C build test`, and
   `.venv/bin/python -m unittest discover -s tests`.
2. **Instruction check:** count the locked instructions in the compiled `lock()` and `unlock()`,
   as I did for section 1. The candidate must remove what it claims to remove.
3. **Correctness on arm64:** `scripts/fence_check.sh` (lock-level mode is the one that counts),
   with 16 threads added. x86 hides missing acquire and release fences. The control
   `unfenced_ticket` must fail.
4. **Sanitizers:** thread, address and undefined behaviour, with two instances held at once.
5. **Model check** where section 3 asks for it, as was done for HCLH. That check assumed
   sequential consistency; questions about fences need a model with store buffers.
6. **Linux x86-64 container:** builds with and without `-Dhardware_cxl`, plus a smoke run. It is
   emulated and has no NUMA, so it gives no performance numbers.
7. **Host screen:** 3 workloads; threads 1, 2, 4, 8, 12, 16, 24, 48; 3 repetitions of 1 s; DRAM and CXL.
8. **Host confirmation** of the survivors: same grid, 5 repetitions of 3 s. Section 2 is applied
   to this run, never to the screen.

Each suite includes the current lock, and `ticket` as the drift reference. Performance is judged
on the host only: this Mac is arm64, so it does not show the cost of x86 locked instructions.

## 6. Machine time on the host

One suite, `experiments/suites/lock_variants.toml`: 90 locks (variants, ports and their bases); threads 1, 2, 4,
8, 12, 16, 24, 48, 72; `contended` and `light`; 5 repetitions of 2 s; DRAM and CXL. About 5.6 h per
environment, **11.3 h in all**, measured time only. A 4 minute smoke comes first. 72 threads are in
because never-yielding FIFO locks collapse when oversubscribed (section 8). `roof` is left out:
Stage A has it.

## 7. Decisions

Answered by the user on 2026-12-03:

| # | Question | Answer |
|---|---|---|
| 1 | Thresholds of section 2, and a tie keeps our code | yes ("adoption rule makes sense") |
| 2 | Start R0 and R1 | yes, done (see section 3) |
| 3 | Build `mcs+localnodes` | yes, and document it well (README, `mcs_family.hpp`) |
| 4 | L3 caches as the clusters of the hierarchical locks | try it |
| 5 | The separate new locks (waiting-array ticket, swap-only MCS, K42, MCSH, Malthusian) | not answered; not built |
| 6 | concurrent-locking's variants | write them from the papers |
| - | Testing | iterate on the Mac, then **one** large DRAM and CXL suite on the host as the double check |

So the Mac is the screen of section 5, step 7, and the host suite is the single confirmation
(steps 7 and 8 become one). R7 still waits for that result and the user.

## 8. Results so far (Mac screen, 2026-12-03)

Apple M1 (4 fast and 4 slow cores, other programs running, no pinning), Homebrew clang 23.1.3, 0.5 s x 5
repetitions, 1, 2, 4 and 8 threads. Data: `data/suites/variants-mac-*` (local, not in git).
**These numbers decide nothing** (section 5).

**Correctness:** all variants pass the fence-free check in lock-level mode at 2, 4, 8 and 16 threads
(the control `unfenced_ticket` fails at each), two instances held at once, and the address and
undefined-behaviour sanitizers. The thread sanitizer is clean for every lock built on atomics; the
software locks race by design, as `yang` does. The same test passes on x86-64 (GCC 13.3, emulated),
except that the four `+yield*us` variants, added later, were only compiled there.

**Models (x86-TSO, exhaustive for 2 or 3 threads):** `yang+fences`, `yang+onefence` and `szymanski+2to4` hold;
dropping `yang`'s announce or exit fence does not. **Dropping the linear elevator's exit fence strands a
waiter**, so concurrent-locking's choice there is not copied.

**Locked instructions (x86-64):** `mcs+relaxed` 3 -> 1 in `lock()`; `ticket+store` 1 -> 0 in `unlock()`;
`cohortPTicket+plain` 3 -> 2 and 1 -> 0 (static counts); `yang+onefence` 8 -> 1 and 3 -> 1 per level (static).

**Noise on this machine:** the `+now` controls are within 4% up to 4 threads, and between 0.69 and 1.36 at 8.
So at 8 threads only larger differences mean anything.

**What it showed:**

1. **How a FIFO lock waits is the largest difference to the references.** Up to 4 threads no variant or
   port of `mcs`, `ticket`, `clh`, `anderson`, `hmcs` or `cohortPTicket` gains 5% twice. Above that, in an interleaved run
   (contended, thousand acquisitions/s, median of 7; median of 5 at 12 and 16):

   | Threads | `mcs` | `mcs+hint` | `ticket` | `ticket+noyield` | `clh` | `ref_litl_clh` |
   |---|---|---|---|---|---|---|
   | 4 | 2559 | 2663 | 2654 | 2608 | 2606 | 2670 |
   | 6 | 1397 | 1902 | 1356 | 2060 | 1456 | 1945 |
   | 8 | 360 | 1089 | 309 | 1377 | 577 | 1056 |
   | 12 | 289 | 1 | 302 | 0 | 161 | 0 |
   | 16 | 204 | 0 | 87 | 0 | 211 | 0 |

   `LockSpinWait` yields after 1024 hints: about 1 us here. That hurts already at 6 threads on 8 cores.
   Never yielding, as the references do, collapses once threads outnumber cores.
2. **Yielding after a time instead of a count is not the answer on the Mac.** `+yield20us`: 1.3x (`mcs`) and
   1.4x (`ticket`) at 6 threads, but 0.2-0.3x at 8 and below the current locks at 12 and 16.
   macOS's `sched_yield` is not Linux's, so the host has to say. **This is Phase 4's question**, with data.
3. **Spin locks:** no variant gains up to 4 threads. `hard_spin+ownline` is 1.2x at 8 threads, contended. Long
   caps lose: 16 us is 0.73 at 8 threads, contended. In `light` every cap gains about 1.1x at 8.
4. **`hbo+l3`** is the only "better" verdict (1.25x and 1.42x at 2 and 4 threads, contended), with made-up clusters.
5. **Software locks:** all within the noise, except `lamport+split`, 0.78 at 8 threads. `yang`'s removed fences
   show nothing here; a full fence is cheap on this CPU and x86 is where it costs [guess].

**Not testable here:** the `mbind` of `mcs+localnodes` (compiled and linked for x86-64, never run: the
container has no NUMA), real L3 clusters, and anything about CXL. The smoke run on the host is first.
