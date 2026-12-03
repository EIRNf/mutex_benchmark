import io
import json
import os
import tempfile
import tomllib
import unittest
from pathlib import Path

import pandas as pd

from scripts.characterize import adjusted_rand_index, agglomerate, characterize_suite
from scripts.inventory import BEHAVIOUR, load_behaviour
from scripts.config import ConfigError, RunPaths, load_config, sweep_values
from scripts.rundir import expected_data_files
from scripts.runner import get_data_file_name
from scripts.settings import resolve_run
from scripts.suite import SuiteRunner, executions, load_suite, suite_from_data

ROOT = Path(__file__).resolve().parents[1]
SUITE_FILE = ROOT / "experiments" / "suites" / "lock_characterization.toml"

# Left out of the characterization suite on purpose (its header says why).
EXCLUDED = {
    "null", "broken", "unfenced_ticket",                                     # controls
    "nsync", "umwait",                                              # built on request
}

THROUGHPUT_SWEEP = ["capture=throughput", "sweep.var=threads"]


class SweepValuesTests(unittest.TestCase):
    def test_explicit_values_run_in_order_and_stop_trims_them(self):
        cfg = load_config(None, [*THROUGHPUT_SWEEP, "sweep.values=1,2,4,8"])
        self.assertEqual(sweep_values(cfg.sweep), [1, 2, 4, 8])
        cfg = load_config(None, [*THROUGHPUT_SWEEP, "sweep.values=[1, 2, 4, 8]", "sweep.stop=4"])
        self.assertEqual(sweep_values(cfg.sweep), [1, 2, 4])
        run = resolve_run(cfg)
        self.assertEqual(run.iter_values, [1, 2, 4])
        self.assertEqual(run.iter_range, [1, 5, 0])
        self.assertEqual(executions(cfg), len(run.mutex_names) * 3 * cfg.repetitions)

    def test_arithmetic_sweeps_are_unchanged(self):
        cfg = load_config(None, [*THROUGHPUT_SWEEP, "sweep.start=2", "sweep.stop=8", "sweep.step=3"])
        self.assertEqual(sweep_values(cfg.sweep), [2, 5, 8])
        self.assertEqual(resolve_run(cfg).iter_values, [2, 5, 8])

    def test_invalid_values_are_refused(self):
        for overrides, message in [
            (["sweep.values=4,2"], "increasing order"),
            (["sweep.values=1,2", "sweep.step=1"], "not both"),
            (["sweep.values=8,16", "sweep.stop=4"], "leave none"),
            (["sweep.values=1,two"], "list of integers"),
            (["sweep.start=1", "sweep.stop=4"], "missing `sweep.step`"),
        ]:
            with self.subTest(overrides=overrides), self.assertRaisesRegex(ConfigError, message):
                load_config(None, [*THROUGHPUT_SWEEP, *overrides])

    def test_a_run_expects_one_file_per_value(self):
        cfg = load_config(None, [*THROUGHPUT_SWEEP, "sweep.values=1,3", "locks.include=spin",
                                 "repetitions=2"])
        names = [os.path.basename(p) for p in expected_data_files(resolve_run(cfg))]
        self.assertEqual(len(names), 4)
        self.assertEqual(sum(name.endswith("threads=3.csv") for name in names), 2)

    def test_sweep_max_trims_explicit_values(self):
        text = """
name = "s"
[defaults]
bench = "max"
capture = "throughput"
locks = { include = ["spin"] }
sweep = { var = "threads", values = [1, 2, 4, 8, 16] }
[[environments]]
name = "a"
[[environments]]
name = "b"
[[experiments]]
name = "roof"
sweep_max = { b = 4 }
"""
        suite = suite_from_data(tomllib.loads(text))
        values = {run.key: sweep_values(run.cfg.sweep) for run in suite.runs}
        self.assertEqual(values, {"a/roof": [1, 2, 4, 8, 16], "b/roof": [1, 2, 4]})


class CharacterizationSuiteTests(unittest.TestCase):
    def test_the_suite_runs_every_registered_lock_but_the_listed_ones(self):
        catalog = set(tomllib.loads((ROOT / "inventory" / "catalog.toml").read_text(encoding="utf-8")))
        suite = load_suite(str(SUITE_FILE))
        for run in suite.runs:
            locks = run.cfg.locks.include
            self.assertEqual(len(locks), len(set(locks)), run.key)
            self.assertEqual(set(locks), catalog - EXCLUDED, run.key)
            self.assertEqual(run.cfg.bench, "max")
            self.assertEqual(sweep_values(run.cfg.sweep), [1, 2, 4, 8, 12, 16, 24, 32, 48, 72])
        keys = [run.key for run in suite.runs]
        self.assertEqual(len(keys), 6)
        placements = {run.environment: run.cfg.memory.placement for run in suite.runs}
        self.assertEqual(placements, {"dram": "process", "cxl": "locks"})


# A synthetic suite: per lock, throughput per thread at a known level, so the
# champions are known in advance. Families from the real inventory.
SYNTHETIC = """
name = "synthetic"

[defaults]
bench = "max"
capture = "throughput"
seconds = 2
repetitions = 2
locks = { include = ["hard_spin", "exp_spin", "ticket", "mcs", "hopscotch", "bakery", "peterson"] }
sweep = { var = "threads", values = [1, 2, 4, 8] }
plot = { layout = "none" }

[[environments]]
name = "dram"

[[environments]]
name = "cxl"

[[experiments]]
name = "roof"

[[experiments]]
name = "light"
workload = { critical_ns = 200, noncritical_ns = 10000 }
"""

# ops/s for one thread; scaling exponent over threads (1 = linear, 0 = flat).
LEVEL = {"hard_spin": 9e6, "exp_spin": 1e7, "ticket": 6e6, "mcs": 5e6, "hopscotch": 4.95e6,
         "bakery": 1e6, "peterson": 2e6}
SCALING = {"hard_spin": 0.1, "exp_spin": 0.2, "ticket": 0.0, "mcs": 0.3, "hopscotch": 0.3,
           "bakery": -0.5, "peterson": -0.6}
TOPOLOGY = [[cpu, 0, cpu % 4, cpu // 4, 0] for cpu in range(8)]   # 4 cores, 8 CPUs


def synthetic_throughput(lock, environment, threads, rep):
    factor = 0.7 if environment == "cxl" else 1.0
    return LEVEL[lock] * factor * threads ** SCALING[lock] * (1 + 0.01 * rep)


def make_synthetic_suite(suite_dir):
    suite = suite_from_data(tomllib.loads(SYNTHETIC))
    SuiteRunner(suite, suite_dir, out=io.StringIO()).create()
    for run in suite.runs:
        run_dir = os.path.join(suite_dir, *run.key.split("/"))
        os.makedirs(os.path.join(run_dir, "raw"))
        settings = resolve_run(run.cfg, RunPaths.for_existing_run(run_dir))
        seconds = run.cfg.seconds
        failures = {}
        for rep in range(run.cfg.repetitions):
            for threads in sweep_values(run.cfg.sweep):
                for lock in LEVEL:
                    path = get_data_file_name(settings, lock, rep, threads=threads)
                    if lock == "peterson" and threads == 8 and rep == 1:
                        failures[os.path.basename(path)] = "timed out after 50s"
                        continue
                    total = synthetic_throughput(lock, run.environment, threads, rep) * seconds
                    with open(path, "w", encoding="utf-8") as handle:
                        for thread in range(threads):
                            # ticket is perfectly fair; spin gives thread 0 most of the lock
                            share = (0.7 if thread == 0 else 0.3 / (threads - 1)) \
                                if lock == "hard_spin" and threads > 1 else 1 / threads
                            handle.write(f"{thread},{seconds},{total * share}\n")
        record = {"status": "complete",
                  "pinning": {"mode": "compact", "topology_columns": ["cpu", "package", "core", "smt", "node"],
                              "topology": TOPOLOGY},
                  "data_points": {"failures": failures}}
        Path(run_dir, "run.json").write_text(json.dumps(record), encoding="utf-8")
    return suite


class CharacterizeTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.suite_dir = os.path.join(self.tmp.name, "suite")
        make_synthetic_suite(self.suite_dir)
        self.result = characterize_suite(self.suite_dir)

    def test_each_family_gets_its_best_lock(self):
        families = self.result.families.set_index("family")
        self.assertEqual(families.loc["spin", "champion"], "exp_spin")
        self.assertEqual(families.loc["queue", "champion"], "mcs")
        self.assertEqual(families.loc["software", "champion"], "peterson")
        self.assertEqual(families.loc["ticket", "champion"], "ticket")
        self.assertEqual(families.loc["spin", "regimes_won"], 4)
        self.assertEqual(families.loc["queue", "champion_cxl"], "mcs")

    def test_profiles_hold_costs_scaling_and_fairness(self):
        p = self.result.profiles.set_index(["environment", "workload", "lock"])
        ticket = p.loc[("dram", "roof", "ticket")]
        self.assertAlmostEqual(ticket["single_ns"], 1e9 / (6e6 * 1.005), places=3)   # median of 2 reps
        self.assertEqual(ticket["cores_threads"], 4)                                  # 4 physical cores
        self.assertAlmostEqual(ticket["jain_cores"], 1.0)
        self.assertLess(p.loc[("dram", "roof", "hard_spin"), "jain_cores"], 0.6)            # unfair by construction
        self.assertTrue(pd.isna(ticket["oversub_threads"]))                           # 8 threads fit 8 CPUs
        self.assertAlmostEqual(ticket["smt_ratio"], 1.0)                              # flat ticket
        self.assertEqual(p.loc[("dram", "roof", "peterson"), "failed_points"], 1)

    def test_a_near_tie_is_flagged(self):
        champions = self.result.champions.set_index(["environment", "workload", "family"])
        queue = champions.loc[("dram", "roof", "queue")]
        self.assertEqual((queue["champion"], queue["runner_up"]), ("mcs", "hopscotch"))
        self.assertTrue(queue["tie"])          # 1% apart, within the noise floor
        self.assertFalse(champions.loc[("dram", "roof", "spin"), "tie"])

    def test_groups_and_outputs(self):
        clusters = self.result.clusters
        self.assertEqual(set(clusters["lock"]), set(LEVEL))
        same = clusters.set_index("lock")["cluster"]
        self.assertEqual(same["mcs"], same["hopscotch"])
        out = Path(self.suite_dir, "characterize")
        names = {p.name for p in out.iterdir()}
        self.assertTrue({"points.csv", "profiles.csv", "champions.csv", "families.csv", "clusters.csv",
                         "summary.md", "scores.png", "map-dram-roof.png",
                         "map-cxl-light-cs200ns-ncs10000ns.png"} <= names)
        summary = (out / "summary.md").read_text(encoding="utf-8")
        self.assertIn("`exp_spin`", summary)
        self.assertIn("timed out", summary)
        self.assertIn("## Within each family", summary)
        self.assertFalse(clusters.set_index("lock").loc["peterson", "outlier"])   # a 1-1 split is no outlier
        points = pd.read_csv(out / "points.csv")
        self.assertEqual(len(points), 4 * 7 * 4 * 2 - 4)   # regimes x locks x threads x reps, less peterson's 4

    def test_saved_groups_are_the_clusters_and_the_inventory_reads_them(self):
        root = Path(self.tmp.name, "root")
        (root / BEHAVIOUR).parent.mkdir(parents=True)
        result = characterize_suite(self.suite_dir, save_groups=str(root / BEHAVIOUR))
        source, behaviour = load_behaviour(root)
        self.assertEqual(source, "suite")
        self.assertEqual(set(behaviour), set(LEVEL))
        clusters = result.clusters.set_index("lock")["cluster"]
        for lock, row in behaviour.items():
            self.assertEqual(row["group"], "collapsed" if clusters[lock] < 0 else str(clusters[lock]), lock)
            self.assertEqual(row["regimes"], "4", lock)
        self.assertEqual(behaviour["ticket"]["lowest_jain"], "1.00")
        self.assertLess(float(behaviour["hard_spin"]["lowest_jain"]), 0.6)

    def test_saving_groups_leaves_out_locks_missing_from_the_inventory(self):
        inventory = Path(self.tmp.name, "inventory.csv")
        kept = sorted(set(LEVEL) - {"hopscotch"})
        inventory.write_text("name,family,ordering,wait,rmw_free\n" +
                             "".join(f"{lock},f,o,w,False\n" for lock in kept), encoding="utf-8")
        path = Path(self.tmp.name, "groups.csv")
        result = characterize_suite(self.suite_dir, inventory_path=str(inventory), save_groups=str(path))
        self.assertEqual(set(result.profiles["lock"]), set(kept))
        self.assertNotIn("hopscotch", path.read_text(encoding="utf-8"))
        self.assertTrue(any("hopscotch" in note for note in result.notes))

    def test_clustering_helpers(self):
        dist = [[0, 1, 9, 9], [1, 0, 9, 9], [9, 9, 0, 1], [9, 9, 1, 0]]
        import numpy as np
        self.assertEqual(agglomerate(np.array(dist, dtype=float), 2), [0, 0, 1, 1])
        self.assertAlmostEqual(adjusted_rand_index([0, 0, 1, 1], ["a", "a", "b", "b"]), 1.0)
        self.assertLess(adjusted_rand_index([0, 1, 0, 1], ["a", "a", "b", "b"]), 0.1)


if __name__ == "__main__":
    unittest.main()
