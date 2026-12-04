# scripts/constants.py

import logging

class Constants:
    """Static defaults and lock sets. Per-run settings live in RunSettings
    (scripts/settings.py), passed explicitly to each function that needs them."""

    class Defaults:

        # =====================================================================
        # LOCK SERIES (building blocks — compose comparison sets from these)
        #
        # Status notes reflect the 2026-07 verification sweeps (breach-
        # detecting critical section, 5 reps x {2,4,8,12,16} threads; see
        # ELEVATOR_SET_COMPARISON.md §7.4-7.10). Locks commented out inside a
        # series are excluded for the stated, still-current reason.
        # =====================================================================

        # -- Unfair spin locks (throughput baselines; no ordering) -----------
        SPIN_SERIES = [
            "exp_spin",
            "hard_spin",
            "cxl_fast_exp",
            # "ttas",       # new 2026-12-03; in no set until it is characterized (Stage A)
            # "wait_spin",  # sleep-based variant; excluded from defaults
        ]

        # -- Ticket locks (FIFO via a serving counter) ------------------------
        TICKET_SERIES = [
            "ticket",
            "anderson",  # array queue lock (was ring_ticket); per-instance since 2026-12-03
        ]

        # -- Queue locks (FIFO via per-thread nodes; hardware RMW) ------------
        QUEUE_SERIES = [
            "mcs",
            "clh",                  # recycles its nodes since 2026-12-03; the Stage A data (2026-12-02)
                                    # is the old code's, which allocated on every lock()
            "hopscotch",
        ]

        # -- Hierarchical / cohort locks (NUMA-structured) ---------------------
        # Since 2026-12-04 (user) their clusters are the machine's NUMA nodes
        # with CPUs (lib/lock/cluster_map.hpp), taken at a thread's first
        # lock(), and their state is in ALLOCATE memory. On a host with one
        # node (the first CXL host, macOS) they have one cluster: flat locks.
        # Results from before are the made-up clusters' (thread id mod N).
        HIERARCHICAL_SERIES = [
            "hmcs",
            "hclh",
            "cohortPTicket",
            "hbo",
        ]

        # -- Classic software mutual exclusion (no RMW atomics) ----------------
        SOFTWARE_CLASSIC_SERIES = [
            "dijkstra",
            "bakery",
            "boulangerie",
            "lamport",
            "knuth",
            "peterson",
            "szymanski",
            # "burns_lamport",  # passes current sweeps; fences added 2026-07-11
            "yang",             # deadlock fixed July 2026; passes the fence-free check
                                # (2026-11-23, 2026-12-02); the best software lock on the
                                # contended workload in both environments (Stage A)
        ]

        # -- Elevator locks (designated-waker scan/tree) -----------------------
        ELEVATOR_SERIES = [
            "linear_cas_elevator",
            "linear_bl_elevator",
            "linear_lamport_elevator",
            "tree_cas_elevator",
            "tree_bl_elevator",
            "tree_lamport_elevator",   # hung once at 2 threads (Stage A, CXL, 2026-12-02)
        ]
        ELEVATOR_NCA_SERIES = [        # the one packed layout kept, as the false-sharing control
            "linear_bl_elevator_nca",
        ]

        # -- Counting-network base locks (Herlihy Ch.12; O(n) unlock scan) -----
        NETWORK_BASE_SERIES = [
            "bitonic_bakery",
            "periodic_cas",
        ]

        # -- NEW DESIGNS: linearizable / overtaking counting locks -------------
        # (linearizable_counting_lock.hpp; the
        #  designs this project contributes — see LINEARIZABLE_COUNTING_ANALYSIS.md)
        NEW_DESIGN_SERIES = [
            "wf_bitonic_cas",       # Design C: waiting filter, O(1) unlock
            "wf_bitonic_bakery",    # RMW-free + distributed + O(1) unlock
            "seq_bitonic_cas",      # Design B: global ticket (repaired 2026-07-11)
            "lw_periodic_cas",
            "hb_bitonic_cas",       # Design G: heartbeat overtaking (2026-07-12)
        ]

        # =====================================================================
        # COMPARISON SETS (select with -s <name>; see MUTEX_SETS below)
        # =====================================================================

        # THE headline comparison: every new design against the measured
        # champion of each classical series. Rebuilt 2026-12-03 (user) from the
        # second full Stage A run on the CXL host (lock_characterization, commit
        # 1422c81; LOCK_PERFORMANCE_PLAN.md, Findings). Score: throughput over the
        # median lock's, geometric mean over 1-24 threads, both environments and
        # all three workloads (1 = typical):
        #   spin ............ exp_spin            1.65 (the lead is the no-work workload, where
        #                                              it barges; contended/light: spin locks 1.01-1.27)
        #   ticket .......... anderson            1.22 (ahead of ticket, 0.97, in all six regimes)
        #   queue ........... mcs                 1.19 (clh 1.21 is within noise: the incumbent stays)
        #   hierarchical .... hmcs                1.17 (one socket, made-up clusters: flat on this host;
        #                                              NUMA-node clusters since 2026-12-04)
        #   elevator ........ linear_bl_elevator  1.37 (RMW-free; linear elevators beat the tree
        #                                              ones, 0.96-1.02, in every regime)
        #   software ........ yang                1.07 (bakery 0.99)
        #   network base .... periodic_cas        0.91 (best base CAS network)
        #   network base .... bitonic_bakery      0.86 (RMW-free; within noise of periodic_cas)
        # Dropped 2026-12-03: hclh (1.05), tree_lamport_elevator (1.00).
        CHAMPIONS_SET = [
            # classical champions
            "exp_spin",
            "anderson",
            "mcs",
            "hmcs",
            "linear_bl_elevator",
            "yang",
            "periodic_cas",
            "bitonic_bakery",
            # new designs (one representative per design; add variants as needed)
            "wf_bitonic_cas",
            "wf_bitonic_bakery",
            "hb_bitonic_cas",
        ]

        # Everything network-related vs the two key baselines.
        NETWORK_SET = (
            ["exp_spin", "mcs"]
            + NETWORK_BASE_SERIES
            + NEW_DESIGN_SERIES
        )

        # The historical elevator-group comparison (kept for continuity with
        # existing plots/data; now composed from series).
        ELEVATOR_SET = (
            ["exp_spin", "mcs"]
            + ELEVATOR_SERIES
            + NETWORK_BASE_SERIES
            + [
                "wf_bitonic_cas",
                "wf_bitonic_bakery",
                "hb_bitonic_cas",
            ]
            + ELEVATOR_NCA_SERIES
        )

        SLEEPER_SET = [
            "dijkstra",
            "dijkstra_nonatomic_sleeper",
            "exp_spin",
            "wait_spin",
            "cpp_std",
            "mcs",
            "lamport",
            "lamport_sleeper",
            # "yang",           # works (see above); left out until yang_sleeper does
            # "yang_sleeper",   # fences fixed 2026-12-02 (passes on arm64), but its
                                # semaphores are never constructed and it hung once at
                                # 32 threads on the host; waits for Phase 4
        ]

        FENCING_SET = [
            "dijkstra",
            "bakery",
            "exp_spin",
            "hard_spin",
        ]

        # Lock list matching the requested paper comparison table.  Keep the
        # order stable so generated CSVs and plots use the same presentation.
        PAPER_SET = [
            "bakery",            
            "boulangerie",
            "lamport",
            "linear_lamport_elevator",
            "linear_bl_elevator",
            "tree_lamport_elevator",
            "tree_bl_elevator",
            "peterson",
            "knuth",
            "exp_spin",
            "ticket",
            "mcs",
            "cxl_fast_exp"
        ]

        # Broad kitchen-sink set (one of everything that works).
        BASE_SET = (
            SPIN_SERIES
            + ["ticket", "mcs", "clh", "hopscotch", "cpp_std", "nsync"]
            + SOFTWARE_CLASSIC_SERIES
            + ELEVATOR_SERIES
            + NETWORK_BASE_SERIES
            + [
                "wf_bitonic_cas",
                "seq_bitonic_cas",
                "lw_periodic_cas",
                "hb_bitonic_cas",
            ]
        )

        # Locks meaningful under CXL/NUMA allocation experiments.
        # note: peterson very slow. CLH was left out because it allocated per lock(), which
        # collapsed in CXL memory; fixed 2026-12-03, to be reconsidered after Stage A.
        CXL_SET = (
            [
                "bakery", "boulangerie", "burns_lamport",
                "dijkstra", "exp_spin",
                "cxl_fast_exp",
                "knuth", "lamport", "mcs", "peterson", "ticket",
                "linear_lamport_elevator", "tree_lamport_elevator",
                "linear_cas_elevator", "linear_bl_elevator",
                "tree_cas_elevator", "tree_bl_elevator",
            ]
            + NETWORK_BASE_SERIES
            + NEW_DESIGN_SERIES
            
        )

        # RMW-free locks only (pure loads/stores/fences).
        SOFTWARE_CXL_SET = [
            "bakery",
            "lamport",
            "linear_bl_elevator",
            "linear_lamport_elevator",
            "tree_bl_elevator",
            "tree_lamport_elevator",
            "peterson",
            "knuth",
            "boulangerie",
            "bitonic_bakery",
            "wf_bitonic_bakery",
        ]

        HARDWARE_CXL_SET = [
            "exp_spin",
            "cxl_fast_exp",
            "ticket",
            "mcs",                  # replaced mcs_local (retired 2026-11-29)
        ]

        COMBINED_CXL_SET = SOFTWARE_CXL_SET + HARDWARE_CXL_SET

        # Locks injected into Tigon by default (via the LD_PRELOAD shim).
        TIGON_SET = [
            "exp_spin",
            "ticket",
            "mcs",
            "cxl_fast_exp",
        ]

        MUTEX_SETS = {
            "champions": CHAMPIONS_SET,   # new designs vs best-of-each-series
            "network": NETWORK_SET,
            "sleeper": SLEEPER_SET,
            "elevator": ELEVATOR_SET,
            "fencing": FENCING_SET,
            "paper": PAPER_SET,
            "base": BASE_SET,
            "cxl": CXL_SET,
            "software_cxl": SOFTWARE_CXL_SET,
            "hardware_cxl": HARDWARE_CXL_SET,
            "combined_cxl": COMBINED_CXL_SET,
            "tigon": TIGON_SET,
        }

        # Default lock list when no -s/-i selection is given.
        MUTEX_NAMES = CHAMPIONS_SET

        CONDITIONAL_COMPILATION_MUTEXES = [
            "nsync",
            "umwait",
        ]

        EXECUTABLE_NAME = "max_contention_bench"
        # Relative to the build directory (RunSettings.build_dir).
        BENCH_EXECUTABLES = {
            "max": "apps/max_contention_bench/max_contention_bench",
            "grouped": "apps/grouped_contention_bench/grouped_contention_bench",
            "min": "apps/min_contention_bench/min_contention_bench",
            "tigon": "apps/tigon_db_bench/bench_ycsb",
            "tigon_ycsb": "apps/tigon_db_bench/bench_ycsb",
            "tigon_tpcc": "apps/tigon_db_bench/bench_tpcc",
        }
        BENCH_N_THREADS = 10
        BENCH_N_SECONDS = 1

        N_PROGRAM_ITERATIONS = 10
        DATA_FOLDER          = "./data/generated"
        LOGS_FOLDER          = "./data/logs"
        EXECUTABLE           = BENCH_EXECUTABLES["max"]
        THREAD_LEVEL         = False
        SCATTER              = False
        LOG                  = logging.INFO
        SKIP                 = 1
        MAX_N_POINTS         = 1000
        LOG_SCALE            = True
        STANDARD_DEVIATION_SCALE = 1.0
        HEATMAP_REFERENCE = "exp_spin"

        LOW_CONTENTION = False
        STAGGER_MS     = 0
        BENCH = 'max'
