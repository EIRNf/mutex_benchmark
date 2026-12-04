# Our locks against three other lock libraries

Written 2026-12-02 by reading the sources. Nothing of theirs was compiled or run: a
divergence is a difference in the code, not a measured one. Updated 2026-12-03, after
`clh`, `hclh` and `anderson` were rewritten from these references and `ttas` was added
(`LOCK_PERFORMANCE_PLAN.md`, progress log).

| Library | Where | Version read | Locks live in |
|---|---|---|---|
| concurrent-locking (Buhr, Dice, Hesselink) | `../concurrent-locking` | `cd94a79`, 2026-11-28 | the top directory; one algorithm per file, `#include`d by `Harness.c` |
| LiTL (Guiroux, Lachaize, Quéma) | `../litl` | `916469c`, 2018-09-10 | `src/*.c` with `include/*.h`; list in `Makefile.config` and the README |
| libslock (David, Guerraoui, Trigonakis) | `../libslock` | `3d81d2e`, 2018-08-29 | `src/*.c` with `include/*.h`; chosen by `LOCK_VERSION` in the Makefile |

Ours is branch `investigate/cxl-allocation-placement` at `ba3a7e3` plus those four changes:
47 registered locks in `lib/lock/`, with families as in `inventory/catalog.toml`.

**Contents:** [1 Summary](#1-summary) ·
[2 One table for all three](#2-one-table-for-all-three) ·
[3 concurrent-locking](#3-concurrent-locking) · [4 LiTL](#4-litl) ·
[5 libslock](#5-libslock) · [6 New categories](#6-new-categories-and-taxonomies) ·
[7 File coverage](#7-file-coverage)

## How a match was decided

Three things were compared: the name, the cited source, and the shape of the code
(what is shared, what a waiter spins on, how the lock is handed over).

| Match | Meaning |
|---|---|
| **same** | same algorithm and shape; differences are waiting, fences, layout or memory |
| **variant** | same algorithm family and source, but a step of the algorithm differs |
| **related** | shares an idea or a part; not the same lock |
| **name only** | same name, different algorithm |
| - | no counterpart |

Papers marked † are not cited in the file; they come from my own knowledge, so check
them before quoting them.

### Differences that apply to every row

These are not repeated in the tables.

| | Ours | concurrent-locking | LiTL | libslock |
|---|---|---|---|---|
| Interface | C++ class, `lock(tid)`/`unlock(tid)` | code inlined in each file's `Worker` | `pthread_mutex_*` through `LD_PRELOAD` | C functions behind `lock_if.h` |
| Atomics | `std::atomic` for RMW locks; software locks use plain accesses plus `Fence`, `AcquireFence`, `ReleaseFence`, `StoreFence` | `volatile` plus `Fence()`; `WO(Fence())` only on weakly ordered CPUs; `-DATOMIC` makes everything C11 seq_cst | `volatile` plus compiler barriers: x86 only | `volatile` plus compiler barriers; extra barriers for Tilera |
| Waiting | a `Wait` policy or `LockSpinWait` (hint, `sched_yield` every 1024 spins) | `await` = `Pause` loop, never yields (`MPAUSE`: monitor/mwait or WFE, MCS and spin lock only) | `CPU_PAUSE`, or a spin-then-futex policy for 4 locks | `PAUSE`, with AMD `PREFETCHW` and tuned back-off under `OPTERON_OPTIMIZE` |
| Memory | most keep their state in an `ALLOCATE` region, so it can go in CXL memory; the hierarchical locks, the software sleepers, `exp_spin`, `hard_spin`, `wait_spin`, `unfenced_ticket` and the system locks do not | static globals and `memalign` | cache-aligned heap | NUMA-aware heap |
| Per-thread arrays | mixed: padded or packed, by lock | mostly packed 8-byte words with only the array start aligned; tree nodes and queue nodes are padded | one line per entry | one line per entry with `ADD_PADDING` (the Makefile default) |

## 1. Summary

**How much overlaps.** Counting each of our 47 locks by its best match in section 2:

| Best match | Locks |
|---|---|
| same (22) | `cpp_std`, `hard_spin`, `ttas`, `ticket`, `anderson`, `mcs`, `clh`, `hclh`, `cohortPTicket`, `bakery`, `lamport`, `knuth`, `peterson`, `szymanski`, `yang`, `burns_lamport`, and the six padded elevators |
| variant (8) | `exp_spin`, `hmcs`, `dijkstra`, `linear_bl_elevator_nca`, and the four software sleepers |
| related (7) | `null`, `unfenced_ticket`, `cxl_fast_exp`, `wait_spin`, `umwait`, `hopscotch`, `boulangerie` |
| name only (0) | `hclh` until 2026-12-03 |
| none (10) | `broken`, `nsync`, `hbo`, the 2 network locks, the 5 counting locks |

**What reading them says about our own code.** Items 1 to 4 were fixed on 2026-12-03 (user);
5 to 7 are unchanged.

1. **`hclh` was not the HCLH lock: rewritten after libslock's `src/hclh.c`.** The old code had
   `next` pointers and each waiter spinning on its *own* node, level by level: the HMCS
   shape with HCLH field names. Its threshold was also never reached: `cluster_id` was set to
   the node's level and never incremented, so the test compared 1 with 4 at a core and 2 with
   8 at a socket. A queue that always had a successor never gave the lock up.
2. **`clh` was the only CLH here that allocated on each acquisition: rewritten.** It now
   takes over the predecessor's node, as all six external versions do.
3. **`anderson` was the only array lock that kept the holder's slot in a static
   `thread_local`: changed.** It is now per thread and per lock, as in LiTL and libslock.
4. **None of our spin locks was a test-and-test-and-set lock: `ttas` added**, after LiTL's
   `ttas.c`. All three libraries have one.
5. **`ticket` puts `next_ticket` and `now_serving` side by side** (normally one cache
   line). concurrent-locking separates them; LiTL and libslock pack them deliberately, so a
   64-bit CAS can try-lock. Ours has the cost of packing without the try-lock.
6. **`szymanski` writes flag value 3 between waiting (2) and leaving the waiting
   room (4).** concurrent-locking goes from 2 straight to 4. It looks harmless (the exit loop
   treats 2 and 3 alike) but it is one extra store.
7. **`dijkstra_nonatomic_sleeper` not re-checking the turn matches
   concurrent-locking's `Dijkstra.c`.** Both rely on the `c[]` scan for exclusion. So that item
   in the plan is a divergence from the 1965 paper, not by itself an exclusion bug.

**Candidates if we add locks.** My suggestions, not decisions; each is described below.

| Gap in our library | Candidate | Source file |
|---|---|---|
| `ttas` has no back-off, and `exp_spin` is TAS | TTAS with capped exponential back-off | `litl/src/backoff.c` |
| software, O(log n), no RMW: `yang` is our only tree | Taubenfeld-Buhr tree; Triangle (Lamport fast path over a tree) | `TaubenfeldBuhr.c`, `Triangle.c` |
| `bakery` numbers grow without bound | black-white bakery | `TaubenfeldBWBakery.c`, `HesselinkBWBakery.c` |
| compact queue locks with no node to pass around | MCSH, Hemlock, Reciprocating | `MCSH.c`, `HemLock.c`, `Reciprocating.c` |
| ticket lock that scales past a few waiters | ticket with waiting array | `TicketWaitingArray.c` |
| a simple NUMA lock | hierarchical ticket | `libslock/src/htlock.c` |

## 2. One table for all three

Every registered lock. File names are relative to `lib/lock/`, `concurrent-locking/`,
`litl/src/` and `libslock/src/`. The letter gives the match: **S** same, **V** variant,
**R** related, **N** name only.

| Our lock | Our file | concurrent-locking | LiTL | libslock |
|---|---|---|---|---|
| *control* | | | | |
| `null` | `null_mutex.cpp` | - | R `empty.c` (passes through to pthread) | - |
| `unfenced_ticket` | `unfenced_ticket_control.cpp` | R `SpinLockTicket.c` (its `volatile` build) | R `ticket.c` | R `ticket.c` |
| `broken` | `broken_lock.cpp` | - | - | - |
| *system* | | | | |
| `cpp_std` | `cpp_std_mutex.cpp` | S `PthreadLock.c` | S `pthreadinterpose.c`; V `pthreadadaptive.c` | S `lock_if.h` (`USE_MUTEX_LOCKS`) |
| `nsync` | `nsync_lock.cpp` | - | - | - |
| *spin* | | | | |
| `hard_spin` | `hardspin_lock.hpp` | V `SpinLock.c`, `SpinLock.h` with `NOEXPBACK` (TTAS) | S `spinlockepfl.c`; V `spinlock.c` (CAS) | S `spinlock.c` |
| `ttas` | `ttas_lock.cpp` | V `SpinLock.c`, `SpinLock.h` with `NOEXPBACK` (weak CAS) | S `ttas.c`; V `ttasepfl.c`, `backoff.c` | V `ttas.c` (random back-off) |
| `exp_spin` | `exp_spin_lock.cpp` | V `SpinLock.c`, `SpinLock.h` (default) | V `backoff.c`, `ttasepfl.c` | V `ttas.c` |
| `cxl_fast_exp` | `cxl_fast_exp_lock.cpp` | - | R `spinlockepfl.c` | R `spinlock.c` |
| `wait_spin` | `wait_spin_lock.cpp` | - | R `mutexee.c` | - |
| `umwait` | `umwait_lock.cpp` | R `SpinLock.h` with `NOEXPBACK` and `MPAUSE` | - | - |
| *ticket* | | | | |
| `ticket` | `ticket_lock.cpp` | S `SpinLockTicket.c` | S `ticket.c`; V `ticketepfl.c` | V `ticket.c` |
| `anderson` | `anderson_lock.cpp` | S `Anderson.c` | S `alockepfl.c` | S `alock.c` |
| *queue* | | | | |
| `mcs` | `mcs_lock.cpp` | S `MCS.c`, `MCS.h`, `MCS3.c`; V `MCS4.c`, `MCSFAS.c`, `MCSK42.c`, `MCSH.c` | S `mcs.c`, `mcsepfl.c`; V `mcstp.c`, `malthusian.c` | S `mcs.c` |
| `clh` | `clh_lock.cpp` | S `CLH.c`, `CLH_Scott_F12.c`; V `CLH_Scott_F14.c` | V `clh.c`, `clhepfl.c` (holder's node in the lock) | S `clh.c` |
| `hopscotch` | `hopscotch_lock.cpp` | R `GraunkeThakkarArray.c`, `GraunkeThakkarList.c` | - | - |
| *hierarchical* | | | | |
| `hmcs` | `HMCS_lock.cpp` | - | V `hmcs.c` (2 levels); V `hyshmcs.c` (adaptive) | - |
| `hclh` | `HCLH_lock.cpp` | - | - | S `hclh.c` |
| `cohortPTicket` | `cohortPTicket_lock.cpp` | - | S `cptltkt.c`; V `ctkttkt.c`; R `cbomcs.c`, `partitioned.c` | R `htlock.c` |
| `hbo` | `hbo_lock.cpp` | - | - | - |
| *software* | | | | |
| `dijkstra` | `dijkstra_lock.cpp` | V `Dijkstra.c` | - | - |
| `dijkstra_nonatomic_sleeper` | `dijkstra_nonatomic_sleeper_lock.cpp` | V `Dijkstra.c` (never sleeps) | - | - |
| `bakery` | `bakery_mutex.cpp` | S `LamportBakery.c`; V `Hehner.c`, `TaubenfeldBWBakery.c`, `HesselinkBWBakery.c` | - | - |
| `boulangerie` | `boulangerie.cpp` | R `LamportBakery.c`, `Hehner.c` | - | - |
| `lamport` | `lamport_lock.hpp` | S `LamportFast.c`; `trylock()` = `WCasLF` in `ElevatorLinear.c`, `ElevatorTree.c` | - | - |
| `lamport_sleeper` | `lamport_sleeper_lock.cpp` | V `LamportFast.c` (never sleeps) | - | - |
| `knuth` | `knuth_lock.cpp` | S `Knuth.c`; V `DeBruijn.c`, `Eisenberg.c` | - | - |
| `knuth_sleeper` | `knuth_sleeper_lock.cpp` | V `Knuth.c` (never sleeps) | - | - |
| `peterson` | `peterson_lock.cpp` | S `Peterson.c` | - | - |
| `szymanski` | `szymanski.cpp` | S `Szymanski.c` | - | - |
| `yang` | `yang_lock.cpp` | S `ZhangYA.c`; R `YangAndersonFast.c` | - | - |
| `yang_sleeper` | `yang_sleeper_lock.cpp` | V `ZhangYA.c` (never sleeps) | - | - |
| `burns_lamport` | `burns_lamport_lock.hpp` | S `WCasBL` in `ElevatorLinear.c`, `ElevatorTree.c`; V `LamportRetract.c`, `BurnsLynch.c` | - | - |
| *elevator* | | | | |
| `linear_cas_elevator` | `linear_elevator.cpp` | S `ElevatorLinear.c` with `-DCAS -DFLAG` | - | - |
| `linear_bl_elevator` | `linear_elevator.cpp` | S `ElevatorLinear.c` with `-DWCasBL -DFLAG` | - | - |
| `linear_lamport_elevator` | `linear_elevator.cpp` | S `ElevatorLinear.c` with `-DWCasLF -DFLAG` | - | - |
| `linear_bl_elevator_nca` | `linear_elevator_nca.cpp` | V as `linear_bl_elevator` (theirs is padded) | - | - |
| `tree_cas_elevator` | `tree_elevator.cpp` | S `ElevatorTree.c` with `-DCAS -DFLAG` | - | - |
| `tree_bl_elevator` | `tree_elevator.cpp` | S `ElevatorTree.c` with `-DWCasBL -DFLAG` | - | - |
| `tree_lamport_elevator` | `tree_elevator.cpp` | S `ElevatorTree.c` with `-DWCasLF -DFLAG` | - | - |
| *network* | | | | |
| `bitonic_bakery` | `bitonic_networks.hpp` | - | - | - |
| `periodic_cas` | `bitonic_networks.hpp` | - | - | - |
| *counting* | | | | |
| `lw_periodic_cas` | `wire_indexed_counting_lock.hpp` | - | - | - |
| `seq_bitonic_cas` | `sequenced_counting_lock.hpp` | - | - | - |
| `wf_bitonic_cas` | `waiting_filter_counting_lock.hpp` | - | - | - |
| `wf_bitonic_bakery` | `waiting_filter_counting_lock.hpp` | - | - | - |
| `hb_bitonic_cas` | `heartbeat_counting_lock.hpp` | - | - | - |

No library has a counting-network lock, so the network and counting families are ours
alone. Only concurrent-locking has software locks or elevators.

## 3. concurrent-locking

A flat directory: 120 C, C++ and header files, of which 71 are lock programs, 5 support
them (`Harness.c`, `Binary.c`, `MCS.h`, `SpinLock.h`, `Communicate.c`), 8 are FCFS
wrappers and 36 are barriers. Build one with `-DAlgorithm=<file name>`. Its `Fence()` is
the same instruction as ours and its harness checks for interference in a similar way.
The README lists the authors' papers: CPE 2015 (N-thread software solutions), CPE 2016 (Dekker made
RW-safe), CPE 2018 (Triangle), CPE 2018 (elevators), TOPC 2023 (MCSH).

### 3.1 Files that match ours

| Ours | Theirs | Match | What it is, and their source | Divergences |
|---|---|---|---|---|
| `cpp_std_mutex.cpp` | `PthreadLock.c` | same | the OS mutex | ours is `std::mutex`, which is a pthread mutex underneath |
| `ttas_lock.cpp` | `SpinLock.c` + `SpinLock.h`, `NOEXPBACK` | variant | TTAS | theirs takes the lock with a weak CAS, ours with an exchange |
| `hardspin_lock.hpp` | `SpinLock.c` + `SpinLock.h`, `NOEXPBACK` | variant | TTAS | theirs reads before the RMW and uses a weak CAS (its comment says this often beats TAS) with a pause; ours retries TAS with neither |
| `exp_spin_lock.cpp` | `SpinLock.c` + `SpinLock.h`, default | variant | TTAS with exponential back-off | theirs backs off from 64 to 65,536 pauses, then starts again at 64, and never yields; ours is TAS, doubles a busy loop 7 times (1 to 64), then yields every time |
| `umwait_lock.cpp` | `SpinLock.h`, `NOEXPBACK` + `MPAUSE` | related | spin lock waiting on a monitored line | theirs uses AMD `monitorx`/`mwaitx` or Arm WFE; ours Intel `umonitor`/`umwait`. As written, their `MPause( lock, == 0 )` monitors the pointer variable, not the lock word, so it looks as if it never waits |
| `ticket_lock.cpp` | `SpinLockTicket.c` | same | ticket lock; cites the MIT "linux:lock" paper | theirs has 32-bit counters on separate lines, releases with a plain `serving += 1`, and `PASS` hands the ticket to unlock; ours has 64-bit counters side by side and releases with `fetch_add` |
| `anderson_lock.cpp` | `Anderson.c` | same | array lock; T. Anderson 1990, as in the 2003 Anderson-Kim-Herman survey, Fig. 2 | theirs corrects the counter at roll-over, so any N works, with packed flags; ours rounds the array to a power of two, pads the slots, and keeps the slot per thread and per lock |
| `mcs_lock.cpp` | `MCS.c` + `MCS.h` | same | MCS 1991, Fig. 5 | theirs has the node on the worker's stack; ours per thread in the region. Ours sets `locked` after the exchange, like their `MCS_OPT1` build. Our `next` accesses are seq_cst |
| `mcs_lock.cpp` | `MCS3.c` | same | the same lock in explicit C11 orderings | closest to ours in ordering; `next` is release/relaxed there |
| `clh_lock.cpp` | `CLH.c` | same | the LH lock: Magnusson, Landin, Hagersten 1994 | their flag is inverted (true = go); the node is a `__thread` variable or passed by the caller, ours is per thread and per lock |
| `clh_lock.cpp` | `CLH_Scott_F12.c` | same | Scott's book, Fig. 4.12: the node holds a `prev` pointer | ours keeps it in the thread's entry instead; `succ_must_wait` has the same sense as our `successor_must_wait` |
| `clh_lock.cpp` | `CLH_Scott_F14.c` | variant | Scott's book, Fig. 4.14: standard interface, the holder's node recorded in `head` | ours finds it by thread id in the thread's entry instead, so an acquisition writes no shared line but the tail and its own node |
| `hopscotch_lock.cpp` | `GraunkeThakkarArray.c` | related | Graunke-Thakkar 1990†, as in the survey, Fig. 3 | same idea: swap {your slot, its value} into the tail and wait for the predecessor's slot to change. Theirs is a 128-bit swap and one toggling bit; ours is a 64-bit swap and a 48-bit epoch that does not repeat |
| `hopscotch_lock.cpp` | `GraunkeThakkarList.c` | related | the same without an N-sized array; MCS 1991, Fig. 4 | the bit is packed into the pointer, so the swap is 64-bit |
| `dijkstra_lock.cpp` | `Dijkstra.c` | variant | Dijkstra 1965 | after taking the turn, ours goes back and reads it again (as the paper does); theirs goes straight on to the `c[]` scan. At exit ours clears the turn first, theirs last ("optional, but increases fairness") |
| `dijkstra_nonatomic_sleeper_lock.cpp` | `Dijkstra.c` | variant | as above | does not re-read the turn, like theirs; sleeps, and never clears the turn |
| `bakery_mutex.cpp` | `LamportBakery.c` | same | Lamport 1974 | ours skips itself in the scan, pads each thread's entry, and stops at the first of the three exit conditions on one read; theirs re-reads the ticket in each condition |
| `boulangerie.cpp` | `LamportBakery.c`, `Hehner.c` | related | Moses and Patkin's boulangerie† | neither has its two changes: stop waiting once a rival's number changes, and check only lower ids when your number is 1 |
| `lamport_lock.hpp` | `LamportFast.c` | same | Lamport 1987, Fig. 2 | `y` free is 0 in ours and `UINTPTR_MAX` in theirs; ours pads `b[]`; theirs takes FCFS wrappers (3.3) |
| `lamport_lock.hpp`, `trylock()` | `WCasLF` in `ElevatorLinear.c`, `ElevatorTree.c` | same | Lamport fast used once to claim `fast` | ours adds acquire and release fences around `fast` |
| `lamport_sleeper_lock.cpp` | `LamportFast.c` | variant | as above | waits for `y` on a semaphore |
| `knuth_lock.cpp` | `Knuth.c` | same | Knuth 1966 | ours sets the turn to itself on entry; theirs has that line commented out. Ours fences between the two exit stores |
| `knuth_sleeper_lock.cpp` | `Knuth.c` | variant | as above | per-rival semaphores with 50 µs timeouts |
| `peterson_lock.cpp` | `Peterson.c` | same | Peterson 1981, Fig. 3 (filter lock) | 0-based levels in ours; otherwise step for step |
| `szymanski.cpp` | `Szymanski.c` | same | Szymanski 1988, Fig. 2 | ours writes 3 between 2 and 4, skips itself in two scans, and yields; theirs only pauses |
| `yang_lock.cpp` | `ZhangYA.c` | same | Yang-Anderson 1995 tree, as in Zhang, Yan, Castaneda 1996, Fig. 5 | level-indexed arrays in theirs, node objects in ours; they fence once after the three entry stores, we fence after each and between the entry reads |
| `yang_lock.cpp` | `YangAndersonFast.c` | related | Yang-Anderson 1995, Fig. 3: the fast-path version | same paper, but a Lamport-style fast path in front, and the tree nodes are the 2-thread algorithms of `Binary.c`, not Yang-Anderson's local-spin nodes |
| `yang_sleeper_lock.cpp` | `ZhangYA.c` | variant | as `yang` | semaphores instead of spinning |
| `burns_lamport_lock.hpp` | `WCasBL` in `ElevatorLinear.c`, `ElevatorTree.c` | same | the one-bit algorithm used once to claim `fast` | ours adds an acquire before `fast` is read and a release after; they have no standalone lock that retries it |
| `burns_lamport_lock.hpp` | `LamportRetract.c`, `BurnsLynch.c` | variant | one-bit algorithm as a full lock: Lamport 1986, Fig. 1; Burns and Lynch 1980 | these hold the bit through the critical section and need no `fast` flag; ours gives the bit back and holds `fast` |
| `linear_elevator.cpp` (3 locks) | `ElevatorLinear.c`, `-DFLAG` and `-DCAS`, `-DWCasBL` or `-DWCasLF` | same | linear elevator; Buhr, Dice, Hesselink, CPE 2018 (cited in `ElevatorTree.c` only) | ours clears its waiting flag and fences *before* the scan, theirs clears it *after*; we scan up, they scan down unless `-DCYCLEUP`; they keep `apply` and `flag` in one padded struct, we pad only the grant flag. Without `-DFLAG` they use one shared `first` variable, which we do not have |
| `linear_elevator_nca.cpp` | the same | variant | packed layout, our false-sharing control | they have no packed build |
| `tree_elevator.cpp` (3 locks) | `ElevatorTree.c`, same options | same | tree elevator; CPE 2018 | their `flags` are packed words, ours padded; their ring wraps at N, ours at a power of two; ours also visits the root level, where a sentinel makes it do nothing |

### 3.2 Locks we do not have

#### Ticket and array

| File | Source | Description |
|---|---|---|
| `TicketWaitingArray.c` | Dice and Kogan, TWA, Euro-Par 2019 | Ticket lock where only the next waiter spins on `serving`; the others spin on a 4,096-slot waiting array shared by all locks, indexed by a hash of the ticket. Marked not yet fenced for weak memory models |
| `FissileTicket.c` | Dice and Kogan, Fissile Locks, NETYS 2020 | A 64-bit ticket lock with a CAS fast path that may barge, behind 2 Reciprocating-lock lanes for threads that fail it |

#### Queue

| File | Source | Description |
|---|---|---|
| `MCSFAS.c` | MCS 1991, Fig. 7 | MCS whose release uses only swap, no CAS. Not strictly FIFO: a thread that slips in during release can overtake |
| `MCS4.c` | the same figure | `MCSFAS.c` in explicit C11 orderings |
| `MCSK42.c` | Scott's book, Fig. 4.10 (K42) | MCS with the standard interface: the node is on the waiter's stack and is spliced out before the critical section. We had a dead `k42_lock.cpp`, deleted 2026-11-29 |
| `MCSH.c` | Hesselink and Buhr, TOPC 2023 | Another standard-interface MCS: a thread that finds the queue empty still waits on a flag in the lock, and the holder leaves its successor in a message field for unlock. Includes Ting-Ching Li's changes |
| `HemLock.c` | Dice and Kogan, SPAA 2021 | One `grant` word per thread, for all locks it uses. The successor takes the grant with swap, and unlock waits for it to be taken |
| `QSpinLock.c` | Long, Linux qspinlock | An MCS queue in front of a test-and-set flag; MCS is released before the critical section. Simplified: separate fields, not a 32-bit word |
| `Reciprocating.c` | Dice and Kogan, PPoPP 2025, Listing 1 | Arrivals push onto a stack; the holder detaches the stack as a segment and serves it. A later thread can overtake a waiter at most once |
| `ReciprocatingGated.c` | the same, arXiv Listing 8 | Same lock with a gate separating one segment's generation from the next |

#### Elevator

| File | Source | Description |
|---|---|---|
| `RMRS.c` | none given | Looks like an ancestor of the tree elevator: arrivals write their id up a tree, the holder queues the waiters it finds on the way down, and a CAS on `first` takes a free lock. Waiters back off until two exits have passed |

#### Software, N threads

| File | Source | Description |
|---|---|---|
| *one-bit and priority scans* | | |
| `LamportRetract.c` | Lamport 1986, Part II, Fig. 1 | One bit per thread; retract it for a lower id, wait for higher ids. Deadlock-free only |
| `BurnsLynch.c` | Burns and Lynch 1980 | Same bit, with a second pass over the lower ids |
| `Burns2.c` | Burns 1981, Fig. 2 | One flag each plus one shared `turn`; losers retract and wait for a quiet flag array |
| `DeBruijn.c` | de Bruijn 1967 | Knuth's algorithm, but the turn moves only if its owner is the leaver or not interested |
| `Eisenberg.c` | Eisenberg and McGuire 1972 | Knuth's line with the turn handed to the next thread that wants in: linear waiting |
| *bakeries* | | |
| `Hehner.c` | Hehner and Shyamasundar 1981 | Bakery without `choosing`: ticket 0 during the doorway, maximum value when idle |
| `TaubenfeldBWBakery.c` | Taubenfeld, DISC 2004, Alg. 2 | Black-white bakery: a colour bit keeps the numbers bounded |
| `HesselinkBWBakery.c` | Hesselink 2016 | The same, with colour and number packed in one word |
| *first come, first served with small variables* | | |
| `Lycklama.c` | Lycklama and Hadzilacos 1991, Fig. 4 | FCFS doorway with two turn bits per thread, then a one-bit lock |
| `LycklamaBuhr.c` | the same, modified by Buhr | The two bits become one value that cycles through 3 |
| `Hesselink.c` | Hesselink 2013, Fig. 4 | Simplified Lycklama-Hadzilacos |
| `AravindF3.c`, `AravindF4.c` | Aravind 2013, Figs. 3 and 4 | Two space-efficient FCFS variants |
| *tournament trees* | | |
| `PetersonT.c` | Peterson and Fischer 1977 | The first tournament: each thread compares with the best opponent in the other subtree |
| `Kessels.c` | Kessels 1982, pp. 140-141 | Minimal tree of 2-thread locks, N - 1 nodes |
| `Lynch.c` | Lynch's book, 10.5.3 | Tree with one intent value per thread and one turn per node |
| `Taubenfeld.c` | Taubenfeld's book, p. 38 | Tree of Peterson locks held in triangular arrays |
| `TaubenfeldBuhr.c` | none given | The same tree with padded nodes and any 2-thread lock from `Binary.c` |
| `PetersonBuhr.c` | none given | Minimal tree with a precomputed path per thread and any lock from `Binary.c` |
| `Zhang2T.c` | none given; by name, Zhang et al. 1996† | Binary tree with local spinning and no turn variable; the left side has priority |
| `ZhangdT.c` | Zhang, Yan, Castaneda 1996, Fig. 14 | Tree of degree d whose nodes are one-bit locks |
| *fast path in front of a tree* | | |
| `YangAndersonFast.c` | Yang and Anderson 1995, Fig. 3 | O(1) without contention, tree otherwise |
| `AndersonKim.c` | Anderson and Kim 2001, Fig. 4 | Fast path that re-opens itself under contention |
| `Triangle.c`, `TriangleMod.c` | none given; CPE 2018 (README) | Lamport fast, else a tree; one 2-thread lock decides between the two routes. `TriangleMod.c` splits it into functions and adds the `ALT` build |
| `Trapezium.c` | comments only | `NEST` Triangle fast paths in a row in front of the tree |
| *other* | | |
| `Arbiter.c` | none given | A server thread grants the lock in round-robin order: needs one extra CPU |
| `Styer.c` | Styer 1992, Fig. 1 | **Incomplete.** The authors found two errors that break exclusion in the paper's outline |

`Binary.c` is the node used by most of the trees. Its build flags choose the 2-thread
algorithm: Peterson (default), `PETERSONU`, `KESSELS2`, `TSAY`, `DEKKERORIG`, `DEKKERA`,
`DEKKERB`, `DEKKERRW` or `DORAN`.

#### Software, 2 threads only

| File | Source | Description |
|---|---|---|
| `DekkerOrig.c` | Dijkstra 1965 (EWD, Eindhoven), pp. 58-59 | Dekker's algorithm as published |
| `DekkerA.c`, `DekkerB.c` | none given | Structured rewrites; B waits without retracting when it has priority |
| `DekkerC.c` | Buhr and Harji 2005, Fig. 3 | Another structured rewrite |
| `DekkerRW.c`, `DekkerRWB.c` | none given; CPE 2016 (README) | Safe when a read overlaps a write: write `last` only if it changes |
| `Doran.c` | Doran and Thomas 1980, Fig. 1 | Dekker without the outer loop |
| `Peterson2.c` | Peterson 1981, Fig. 1 | Peterson's 2-thread lock |
| `Peterson2T.c` | none given | The 2-thread form of `PetersonT.c`: one 3-valued variable each |
| `Kessels2.c` | Kessels 1982, p. 137 | Peterson with the turn split in two, so each variable has one writer |
| `Tsay.c` | Tsay 1998 | Peterson where the loser spins on one variable only |

#### Software route with a hardware fast path

| File | Source | Description |
|---|---|---|
| `TrapeziumHW.c` | none given | `Trapezium.c` with each Lamport fast path replaced by one CAS |

### 3.3 Not locks by themselves

**FCFS wrappers** (build a FCFS-capable lock with `-DFCFS=<file name>`). Each puts a
doorway in front of an unfair lock, so it serves threads in arrival order without RMW.
The locks that accept them are `Burns2`, `BurnsLynch`, `LamportFast`, `Peterson`,
`SpinLock` and `TaubenfeldBuhr`.

| File | Source | Description |
|---|---|---|
| `FCFS.h` | - | the empty wrapper (default) |
| `FCFSTest.h` | - | `-DFCFSTest` checks arrival order at run time, under a spin lock |
| `FCFS_LH.h` | Lycklama and Hadzilacos 1991, Fig. 4 | works with any of the locks above |
| `FCFS_AR_NA.h` | Aravind 2013, Fig. 4 | works with any |
| `FCFS_AR_BL.h` | Aravind 2013, Fig. 3 | `BurnsLynch` only: shares its `intents` |
| `FCFS_WH13_BL.h` | Hesselink 2013, Fig. 2 | `BurnsLynch` only |
| `FCFS_WH15.h` | Hesselink 2015, Fig. 2 | four shared bits per thread |
| `FCFS_WH24.h` | none given | one counter per thread, odd while waiting |

**Barriers** (build with `-DBARRIER`). All threads wait for all others; none of them gives
mutual exclusion, and nothing in our benchmark corresponds to them.

| Kind | Files |
|---|---|
| One shared counter (fetch-and-increment) | `BarrierFaiSR.c`, `BarrierFaiDim.c` (Dimitrovsky), `BarrierFaiEpoch.c`, `BarrierFaiEpochS.c`, `BarrierFaiMR.c`, `BarrierFaiMRS.c`, `BarrierTicketDiv.c` (Parsons) |
| Symmetric, log N rounds | `BarrierButterfly.c` (Brooks 1986), `BarrierDissem.c` (Hensgen, Finkel, Manber 1988), `BarrierDissemMCS.c` (MCS 1991, Fig. 10) |
| Symmetric, every thread checks all | `BarrierCycling.c` |
| Tournament and combining trees | `BarrierTour.c` (Hensgen et al. 1988), `BarrierTourMCS.c` (Fig. 11), `BarrierTreeCombMCS.c` (Fig. 9), `BarrierTreeMCS.c` (Fig. 12) |
| Static trees | `BarrierTree1.c` (a chain), `BarrierTree2.c` (binary), `BarrierTreeDary.c`, `BarrierTreeFlat.c`, `BarrierTreeFlatSR.c` (Berger and Stamatakis 2010) |
| Token ring | `BarrierRing.c` (two passes), `BarrierRingAravind.c`, `BarrierRingAravindM.c` (Aravind 2018) |
| Sense switching | `BarrierSenseSwitch.c` (Hensgen et al. 1988) |
| Arrival list (swap) | `BarrierStack.c` |
| Group (any G of N threads pass) | `BarrierG.c`, `BarrierGStack.c`, `BarrierGPthread.c` |
| Library or blocking | `BarrierPthread.c`, `BarrierSem.c` (Downey 2016), `BarrierC++Mutex.cc`, `BarrierC++STD.cc` |
| Support code | `BarrierWorker.c`, `BarrierWorkerG.c`, `BarrierCallback.h`, `BarrierQuorum.h` |

**Baseline:** `Communicate.c` is not a lock. Threads write a shared variable and fence, to
measure what cache communication alone costs.

### 3.4 Names in their scripts that are not in the repository

`ElevatorLinear2` and `ElevatorTree2` (`runallElevator`), `Rectangle` (`runallRectangle`)
and `HesselinkBWBakery2` (`runallBWB`).

## 4. LiTL

26 algorithms, one `src/X.c` and `include/X.h` each (Mutexee's code is in
`include/mutexee_in.h`). Four of them (MCS, CLH, C-BO-MCS, Malthusian) are built twice,
with a spin and a spin-then-park policy (`src/waiting_policy.h`: 2,700 pauses, then
futex), giving 30 libraries. Files ending in `epfl` are libslock's locks, adapted. The
README table gives each lock's paper. It is the closest project to our preload shim, whose header says it is LiTL-style.

Two things apply to every lock here. With condition variables enabled (the default), each
also takes a real pthread mutex while it holds its own lock. And the NUMA locks read the
real node on each acquisition (`rdtscp`), where ours use the thread id.

### 4.1 Files that match ours

| Ours | Theirs | Match | What it is, and their source | Divergences |
|---|---|---|---|---|
| `cpp_std_mutex.cpp` | `pthreadinterpose.c` | same | plain pthread mutex, wrapped for a fair comparison | none that matters |
| `cpp_std_mutex.cpp` | `pthreadadaptive.c` | variant | glibc's `PTHREAD_MUTEX_ADAPTIVE_NP` | spins before it sleeps; we have no adaptive mutex |
| `null_mutex.cpp` | `empty.c` | related | passes each call to pthread | shows the cost of interposing; ours does no locking at all |
| `hardspin_lock.hpp` | `spinlockepfl.c` | same | test-and-set; libslock | theirs pauses between attempts |
| `hardspin_lock.hpp` | `spinlock.c` | variant | CAS spin lock; Scott's book | CAS to take *and* to release; pauses |
| `ttas_lock.cpp` | `ttas.c` | same | TTAS without back-off; Anderson 1990 | ours was written from it; the pause between reads is `yield` on arm64 |
| `exp_spin_lock.cpp` | `backoff.c` | variant | TTAS with exponential back-off; from Concurrency Kit | theirs reads before the RMW and backs off from 512 to about a million pauses, capped, never yielding |
| `exp_spin_lock.cpp` | `ttasepfl.c` | variant | TTAS with random back-off; Anderson 1990, libslock | a random delay under a limit that doubles to 1,000, kept per thread across acquisitions |
| `cxl_fast_exp_lock.cpp` | `spinlockepfl.c` | related | as above | ours yields every 64 failures and has the flag in its own region |
| `wait_spin_lock.cpp` | `mutexee.c` | related | Mutexee; Falsafi et al. 2016 | both are test-and-set locks whose losers block; see 4.2 |
| `ticket_lock.cpp` | `ticket.c` | same | ticket lock; Lockless Inc. | two 32-bit counters in one word, so a 64-bit CAS can try-lock; plain store to release |
| `ticket_lock.cpp` | `ticketepfl.c` | variant | ticket lock; libslock | waits in proportion to its distance from the front; yields when more than 20 behind |
| `anderson_lock.cpp` | `alockepfl.c` | same | array lock; Anderson 1990, libslock | the same shape since 2026-12-03; theirs has 16-bit flags and a fixed maximum of 512 slots |
| `mcs_lock.cpp` | `mcs.c` | same | MCS 1991; from RCL | spin or spin-then-park; `spin` set before the exchange. Our removed `mcs_sleeper` was the parking version |
| `mcs_lock.cpp` | `mcsepfl.c` | same | MCS; libslock | `PREFETCHW` and long pauses; `spin` set after the exchange, like ours |
| `clh_lock.cpp` | `clh.c` | variant | CLH; Scott's book | both recycle the predecessor's node; theirs records the holder's node in `impl->head` and can park. No try-lock (always EBUSY) |
| `clh_lock.cpp` | `clhepfl.c` | variant | CLH; libslock | as `clh.c`, with prefetching |
| `HMCS_lock.cpp` | `hmcs.c` | variant | HMCS; Chabbi, Fagan, Mellor-Crummey 2015 | 2 levels (node, global) and 100 local hand-offs; ours has 3 (core, socket, root), from made-up sizes, with a threshold of 8 at a core |
| `HMCS_lock.cpp` | `hyshmcs.c` | variant | AHMCS; Chabbi and Mellor-Crummey 2016 | adds a fast path to the global lock and moves each thread between levels by how contended it finds them |
| `cohortPTicket_lock.cpp` | `cptltkt.c` | same | C-PTL-TKT; Dice, Marathe, Shavit 2015 | 100 hand-offs against our 64; the batch counter carries over, ours restarts; unlock uses a recorded `top_home`, so a thread may migrate. Ours took cohort = thread id mod 2; since 2026-12-04 the NUMA node the thread runs on at its first `lock()`, kept for its later acquisitions |
| `cohortPTicket_lock.cpp` | `ctkttkt.c` | variant | C-TKT-TKT; same paper | global lock is a plain ticket lock. We had this as `cohortTicket`, removed 2026-12-02 |
| `cohortPTicket_lock.cpp` | `cbomcs.c` | related | C-BO-MCS; same paper | back-off global lock, local MCS. Closest removed lock: `cohortMCS` (MCS at both levels) |
| `cohortPTicket_lock.cpp` | `partitioned.c` | related | partitioned ticket lock; Dice 2011 | this is our cohort lock's global half, on its own |

### 4.2 Locks we do not have

| File | Our family | Source | Description |
|---|---|---|---|
| `ttasepfl.c`, `backoff.c` | spin | Anderson 1990; Concurrency Kit | TTAS with back-off; see 4.1. Our `ttas` has none |
| `partitioned.c` | ticket | Dice, SPAA 2011 | A ticket lock whose `grant` is spread over several padded slots, so fewer threads spin on each |
| `malthusian.c` | queue | Dice 2015 | MCS that moves surplus waiters to a passive list and cycles the rest. About 1 unlock in 1,024 takes the oldest passive thread, to keep it fair in the long run |
| `mcstp.c` | queue | He, Scherer, Scott 2005; from RCL | MCS that publishes time stamps: a waiter gives up after 50 µs, and unlock skips waiters that look preempted. Needs PAPI for its clock |
| `mutexee.c`, `include/mutexee_in.h` | spin or system | Falsafi et al. 2016; from lockin | Spin then futex, learning from its misses how long to spin. Unlock waits a moment for a spinner to take the lock before it pays for a wake-up |
| `cbomcs.c`, `ctkttkt.c` | hierarchical | Dice, Marathe, Shavit 2015 | See 4.1 |
| `hyshmcs.c` | hierarchical | Chabbi and Mellor-Crummey 2016 | See 4.1 |
| `htlockepfl.c` | hierarchical | David, Guerraoui, Trigonakis 2013; libslock | Hierarchical ticket lock; see `htlock.c` in section 5. The try-lock is not implemented |
| `pthreadadaptive.c` | system | glibc | See 4.1 |
| `concurrency.c` | *new: instrumentation* | - | Not a lock: records the average and maximum number of threads at a pthread mutex. Can be stacked on another library |

The spin-then-park builds (`clh`, `mcs`, `cbomcs`, `malthusian`) are the same algorithms
with another way to wait, which is how our Phase 4 plans to replace the sleeper locks.

### 4.3 Infrastructure

`src/interpose.c` corresponds to our `preload/pthread_lock_shim.cpp`. It interposes mutexes,
condition variables, `pthread_spin_*` and `pthread_rwlock_*` (readers are made exclusive), finds each lock through a hash table
(CLHT), and keeps one context per thread and lock. Ours writes a pointer into the mutex
itself, handles mutexes and condition variables only, and has scopes and registered sites for CXL. `paper/`
holds results from three machines and patches, no locks. The `gflags` branch has no commits that `master` lacks.

## 5. libslock

10 implementations in `src/`, plus the pthread mutex in `include/lock_if.h`. It
comes with the SOSP 2013 paper "Everything you always wanted to know about synchronization
but were afraid to ask". The files name their authors but mostly cite no papers.

### 5.1 Files that match ours

| Ours | Theirs | Match | What it is | Divergences |
|---|---|---|---|---|
| `cpp_std_mutex.cpp` | `include/lock_if.h`, `USE_MUTEX_LOCKS` | same | pthread mutex | none that matters |
| `hardspin_lock.hpp` | `spinlock.c` | same | test-and-set | theirs pauses; one byte, padded |
| `ttas_lock.cpp` | `ttas.c` | variant | TTAS with random back-off | ours does not back off |
| `exp_spin_lock.cpp` | `ttas.c` | variant | TTAS with random back-off | a delay below a per-thread limit that doubles to 1,000 on each lost race; never yields. Despite the name, `exp_spin` is TAS |
| `cxl_fast_exp_lock.cpp` | `spinlock.c` | related | as above | ours yields every 64 failures |
| `ticket_lock.cpp` | `ticket.c` | variant | ticket lock with proportional back-off | on x86 waits by its distance from the front and yields when more than 20 behind; 32-bit counters in one word, 64-bit CAS try-lock |
| `anderson_lock.cpp` | `alock.c` | same | array lock, from *The Art of Multiprocessor Programming* | slot index kept per thread and lock; 16-bit flags; 80 slots unless redefined. Ours has the same shape since 2026-12-03 (it cleared its slot on entry before) |
| `mcs_lock.cpp` | `mcs.c` | same | MCS | `waiting` set after the exchange, like ours; caller passes the node |
| `clh_lock.cpp` | `clh.c` | same | CLH | the caller keeps its node and the predecessor's, ours keeps them in the lock by thread id. The try-lock always fails |
| `cohortPTicket_lock.cpp` | `htlock.c` | related | hierarchical ticket lock | also local ticket locks under a global one, but see 5.2 |
| `HCLH_lock.cpp` | `hclh.c` | same | HCLH (Luchangco, Nussbaum, Shavit 2006†) | ours was written from it. It swaps where theirs loops on CAS, stores where theirs recycles with CAS, and took the cluster from the thread id (8 threads each) where theirs pins the thread and uses its socket; since 2026-12-04 ours takes the NUMA node the thread runs on at its first `lock()`. In both, a thread must not change cluster: a model of our version deadlocks if it does |

### 5.2 Locks we do not have

| File | Our family | Description |
|---|---|---|
| `htlock.c` | hierarchical | Hierarchical ticket lock (hticket): taking the global lock gives the local lock up to 128 tickets, counted *down*, so node mates enter without touching the global lock. Waiting grows with distance |
| `rw_ttas.c` | *new: reader-writer* | TTAS read-write lock: reader count and writer bit in one word, changed by CAS. "Not used in paper, not optimized" |
| `gl_lock.c` | *new: reader-writer, two-level* | Global read-write lock over counters for local and global readers and writers. "Not used in any of the tests" |

### 5.3 Infrastructure

`include/atomic_ops.h` wraps the atomics per platform and `include/platform_defs.h`
describes four machines. `bmarks/` holds benchmarks, including the latency of single
atomics (`atomic_bench.c`, `individual_ops.c`) and the average queue at a ticket lock
(`measure_contention.c`); it has no more locks. `samples/` has two examples.

## 6. New categories and taxonomies

### 6.1 Categories we would have to add

| Category | Where | Why it does not fit ours |
|---|---|---|
| Two-thread locks | concurrent-locking, 11 files | our benchmarks run N threads. They matter as parts: our `yang` tree, and most of their trees, are made of 2-thread locks |
| Tournament trees as a family | concurrent-locking, 9 files, plus 6 with a fast path in front | our `software` family mixes O(n) scans with one O(log n) tree (`yang`) |
| Fast path plus tree (Triangle, Trapezium) | concurrent-locking | two software locks combined; constant cost without contention |
| FCFS wrappers | concurrent-locking, 6 wrappers | adds an ordering to another lock. Our nearest idea is Design C's waiting filter |
| Server thread (arbiter) | concurrent-locking, `Arbiter.c` | needs an extra thread; delegation locks (RCL, flat combining) would go here too |
| Barriers | concurrent-locking, 32 algorithms | not mutual exclusion |
| Standard-interface queue locks | `MCSK42.c`, `MCSH.c`, `CLH_Scott_F14.c` | a property rather than a family: does unlock need something from lock? |
| Overtaking by design, for throughput | `Reciprocating*.c`, `malthusian.c`, `FissileTicket.c` | queue locks that are not FIFO; our `ordering` field covers it, our `queue` family suggests FIFO |
| Concurrency restriction | `malthusian.c` | keeps some waiters away from the lock to save cache and CPU |
| Preemption-tolerant queue locks | `mcstp.c` | waiters can time out and be skipped |
| Adaptive spin-then-park | `mutexee.c`, `pthreadadaptive.c` | changes its waiting at run time |
| Reader-writer locks | libslock, 2 files | shared mode; our interface has only exclusive |
| Instrumentation | `concurrency.c`, `empty.c`, `Communicate.c` | close to our `control` family: they measure the harness, not a lock |

### 6.2 How each library groups its locks

| Library | Its grouping | What we could use |
|---|---|---|
| concurrent-locking | By study, one `runall*` script each: `Dekker` (two-thread, two-thread as tree nodes, N-thread), `BWB` (bakeries), `CLH`, `MCS`, `MCSH` (hardware queue locks), `Elevator`, `Triangle`, `Trapezium`, `Rectangle`, `FCFS` and `FCFSALG`, `Barrier` and `BarrierG`. Every lock runs contended and with `FAST`, one thread alone | a fast-path (uncontended) number beside each contended one |
| concurrent-locking, orthogonal | build flags: `ATOMIC` (seq_cst or plain plus fences), `WO` fences, `MPAUSE`, `PASS`, `TB` (triangular tree or minimal tree), the 2-thread algorithm in `Binary.c` | treat fences and tree nodes as options of a lock, not as separate locks |
| LiTL | `{algorithm}_{waiting policy}`: `original`, `spinlock`, `spin_then_park`. Its README also records each lock's origin and whether it can try-lock | the same split as our Phase 4; also a "try-lock: yes, no, emulated" column |
| libslock | flat: simple locks (TAS, TTAS, ticket), queue locks (array, MCS, CLH), hierarchical (HCLH, hticket), and two reader-writer locks (grouped here by me; its README only lists them) | - |

### 6.3 Where our taxonomy differs

- `anderson` is under `ticket` with us because it takes a ticket. The others treat the
  array lock as a queue lock: each waiter has its own place to spin.
- Our `elevator` family is the same idea as theirs, from the same authors.
- `network` and `counting` exist only here.
- We separate `system` from `spin`; LiTL's policies make the same distinction per lock.

## 7. File coverage

Every lock file in each library and where it is described, to check that nothing is missing.

| Library | Files | Described in |
|---|---|---|
| concurrent-locking | 71 lock programs | 3.1, 3.2 |
| | `Binary.c`, `MCS.h`, `SpinLock.h`, `Communicate.c`, `Harness.c` | 3.1 to 3.3 |
| | 8 `FCFS*.h` | 3.3 |
| | 36 `Barrier*` (32 algorithms, 4 support files) | 3.3 |
| | `run1`, 14 `runall*`, `README.md` | 3.4, 6.2 |
| LiTL | 26 `src/*.c` locks with their `include/*.h`, and `include/mutexee_in.h` | 4.1, 4.2 |
| | `interpose.c`, `interpose.h`, `interpose.map`, `liblock.in`, `utils.c`, `utils.h`, `waiting_policy.h`, `padding.h`, `topology.in`, `paper/` | infrastructure: 4, 4.3 |
| libslock | 10 `src/*.c` locks with their `include/*.h`, and `lock_if.h` | 5.1, 5.2 |
| | `atomic_ops.h`, `platform_defs.h`, `utils.h`, `bmarks/`, `samples/`, `scripts/` | 5.3 |

Not read line by line: the bodies of the cited barriers (I read their headers and the
uncited ones' code), `Harness.c` past line 420, LiTL's condition-variable code, and the
benchmark programs in `bmarks/`.
