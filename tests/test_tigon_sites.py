"""Tigon's lock-injection sites and the preload shim's settings for them."""

import json
import os
import tempfile
import unittest
from pathlib import Path

from scripts import shim
from scripts.config import ConfigError, RunPaths, load_config, with_run_defaults
from scripts.rundir import RunRecord, read_record
from scripts.runner import get_command, get_data_file_name
from scripts.settings import resolve_run
from scripts.suite import load_suite

ROOT = Path(__file__).resolve().parent.parent

BASE = ["bench=tigon_ycsb", "capture=throughput", "sweep.var=threads", "sweep.start=4",
        "sweep.stop=8", "sweep.step=4"]


def tigon_run(*overrides, reuse=False, run_dir=None):
    cfg = load_config(None, [*BASE, *overrides])
    if run_dir is None:
        paths = RunPaths(data="d", plots="p", logs="l", run_dir=None, reuse=reuse)
    else:
        paths = RunPaths.for_new_run(cfg.name, run_dir=run_dir)
    return resolve_run(cfg, paths, skip_build=False)


def flag(command, name):
    return command[command.index(name) + 1]


class SiteSettingsTests(unittest.TestCase):
    def test_new_runs_default_to_the_latch_site_and_auto_fences(self):
        cfg = with_run_defaults(load_config(None, BASE))
        self.assertEqual(cfg.tigon.sites, ["latch"])
        self.assertEqual(cfg.tigon.shim_fence, "auto")
        # Not for the other benches.
        self.assertIsNone(with_run_defaults(load_config(None, ["bench=max"])).tigon.sites)

    def test_sites_are_validated(self):
        load_config(None, [*BASE, "tigon.sites=latch,btree"])
        load_config(None, [*BASE, "tigon.sites=none", "locks.include=uninjected"])
        for bad, message in [
            ("tigon.sites=latch,index", "names 'index'"),
            ("tigon.sites=latch,latch", "twice"),
            ("tigon.sites=none,latch", "cannot be combined"),
            ("tigon.shim_fence=sometimes", "tigon.shim_fence"),
        ]:
            with self.subTest(bad=bad), self.assertRaisesRegex(ConfigError, message):
                load_config(None, [*BASE, bad])

    def test_no_site_means_no_lock_to_compare(self):
        with self.assertRaisesRegex(ConfigError, "uninjected"):
            load_config(None, [*BASE, "tigon.sites=none", "locks.include=ticket"])

    def test_uninjected_is_a_tigon_only_pseudo_lock(self):
        with self.assertRaisesRegex(ConfigError, "only applies to the Tigon benches"):
            load_config(None, ["bench=max", "locks.include=uninjected"])


class CommandTests(unittest.TestCase):
    def test_registered_scope_thread_count_and_stats_file(self):
        run = tigon_run("locks.include=ticket", "tigon.sites=latch,btree")
        command = get_command(run, "ticket", threads=8, shim_stats_file="l/x.shim.txt")
        self.assertEqual(command[:2], ["env", "TIGON_LOCK_SITES=latch,btree"])
        self.assertEqual(flag(command, "-s"), "registered")
        self.assertEqual(flag(command, "-n"), str(8 + shim.EXTRA_THREADS))
        self.assertEqual(flag(command, "-f"), "l/x.shim.txt")
        self.assertIn("--threads=8", command)

    def test_fences_are_off_only_for_locks_that_passed_the_fence_free_check(self):
        run = tigon_run("locks.include=ticket", "tigon.sites=latch")
        self.assertEqual(flag(get_command(run, "ticket", threads=4), "-F"), "0")
        self.assertEqual(flag(get_command(run, "boulangerie", threads=4), "-F"), "0")
        self.assertEqual(flag(get_command(run, "dijkstra_nonatomic_sleeper", threads=4), "-F"), "1")
        self.assertEqual(flag(get_command(run, "hbo", threads=4), "-F"), "1")       # hangs
        self.assertEqual(flag(get_command(run, "futex", threads=4), "-F"), "1")     # never checked
        forced = tigon_run("locks.include=ticket", "tigon.shim_fence=on")
        self.assertEqual(flag(get_command(forced, "ticket", threads=4), "-F"), "1")
        off = tigon_run("locks.include=ticket", "tigon.shim_fence=off")
        self.assertEqual(flag(get_command(off, "hbo", threads=4), "-F"), "0")

    def test_uninjected_runs_tigon_without_the_shim(self):
        run = tigon_run("locks.include=uninjected", "tigon.sites=btree")
        command = get_command(run, "uninjected", threads=4)
        self.assertEqual(command[:2], ["env", "TIGON_LOCK_SITES=btree"])
        self.assertNotIn("./scripts/with_lock.sh", command)
        self.assertTrue(command[2].endswith("apps/tigon_db_bench/bench_ycsb"))

    def test_recorded_runs_keep_their_command_and_file_names(self):
        old = tigon_run("locks.include=ticket", reuse=True)
        self.assertIsNone(old.tigon_sites)
        command = get_command(old, "ticket", threads=8)
        self.assertEqual(command[0], "./scripts/with_lock.sh")
        self.assertEqual(flag(command, "-n"), "128")
        self.assertEqual(flag(command, "-s"), "app")
        self.assertNotIn("-F", command)
        self.assertNotIn("sites-", get_data_file_name(old, "ticket", 0, threads=8))

    def test_sites_are_declared_in_file_names(self):
        run = tigon_run("locks.include=ticket", "tigon.sites=latch,btree")
        self.assertIn("-sites-latch+btree-", get_data_file_name(run, "ticket", 0, threads=8))


class InstanceTests(unittest.TestCase):
    def test_locks_whose_instances_share_state_are_left_out(self):
        for sites in ("latch", "btree", "latch,btree"):
            run = tigon_run("locks.include=ticket,mcs_local,hopscotch_local", f"tigon.sites={sites}")
            self.assertEqual(run.mutex_names, ["ticket"])
            self.assertIn("class-level", run.refused_locks["mcs_local"])
            self.assertIn("per-thread", run.refused_locks["hopscotch_local"])

    def test_a_function_local_static_does_not_make_one_lock(self):
        self.assertIsNone(shim.tigon_unusable("exp_spin", ["latch", "btree"]))

    def test_nothing_left_is_an_error(self):
        with self.assertRaisesRegex(ConfigError, "no lock in the selection"):
            tigon_run("locks.include=clh", "tigon.sites=latch")


class StatsTests(unittest.TestCase):
    TEXT = ("lock_name=ticket\nscope=registered\nfence=0\nmax_threads=10\nclaimed_mutexes=978\n"
            "peak_live_threads=8\nsite.latch.claimed=5\nsite.latch.found_held=9115\n"
            "site.btree.claimed=973\nsite.btree.trylock_busy=0\n")

    def test_parse(self):
        stats = shim.parse_stats(self.TEXT)
        self.assertEqual(stats["lock_name"], "ticket")
        self.assertEqual(stats["fence"], 0)
        self.assertEqual(stats["peak_live_threads"], 8)
        self.assertEqual(stats["sites"]["latch"], {"claimed": 5, "found_held": 9115})
        self.assertEqual(stats["sites"]["btree"]["claimed"], 973)

    def test_run_json_records_the_injection_and_every_points_counters(self):
        with tempfile.TemporaryDirectory() as tmp:
            run_dir = os.path.join(tmp, "run")
            run = tigon_run("locks.include=ticket,mcs_local,uninjected", "tigon.sites=latch,btree",
                            run_dir=run_dir)
            record = RunRecord(run)
            with self.assertLogs("scripts.logger", level="WARNING"):
                record.start()
            os.makedirs(run.logs_folder, exist_ok=True)
            data_file = get_data_file_name(run, "ticket", 0, threads=4)
            with open(shim.stats_path(run.logs_folder, data_file), "w") as handle:
                handle.write(self.TEXT)
            record.finish("complete")
            data = read_record(run_dir)
        injection = data["tigon_injection"]
        self.assertEqual(injection["sites"], ["latch", "btree"])
        self.assertEqual(injection["shim_scope"], "registered")
        self.assertIn("mcs_local", injection["refused_locks"])
        self.assertEqual(injection["locks"]["ticket"]["shim_fence"], False)
        self.assertEqual(injection["locks"]["ticket"]["fence_check"]["result"], "passed")
        self.assertEqual(injection["locks"]["uninjected"], {"injected": False})
        point = data["shim_stats"][os.path.basename(data_file)]
        self.assertEqual(point["sites"]["btree"]["claimed"], 973)
        json.dumps(data)


class SuiteTests(unittest.TestCase):
    def test_the_sites_suite_runs_each_site_alone_together_and_none(self):
        suite = load_suite(str(ROOT / "experiments" / "suites" / "tigon_sites.toml"))
        names = [run.key for run in suite.runs]
        for name in ["ycsb-sites-latch-zipf-0", "ycsb-sites-btree-zipf-0.99", "ycsb-sites-latch+btree-zipf-0",
                     "ycsb-sites-none-zipf-0", "tpcc-sites-btree-partition_ratio-quarter",
                     "tpcc-sites-none-partition_ratio-threads"]:
            self.assertIn(name, names)
        self.assertEqual(len(names), 16)


if __name__ == "__main__":
    unittest.main()
