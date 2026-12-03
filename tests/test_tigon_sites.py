"""Tigon's lock-injection sites and the preload shim's settings for them."""

import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from scripts import shim, tigon_stats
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


# No registered lock shares state between instances any more (clh and anderson did, until
# 2026-12-03), so the refusal is tested with facts like the ones those two had.
shared_state = mock.patch.object(shim, "_instance_state", lambda: {
    "clh": {"static": ["CLHMutex::tail"], "thread_local": ["CLHMutex::node"]},
    "anderson": {"static": [], "thread_local": ["AndersonMutex::my_ticket_"]},
})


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
        with self.assertRaisesRegex(ConfigError, "only applies to the Tigon benches"):
            load_config(None, ["bench=max", "locks.include=tigon_baseline"])

    def test_the_baseline_may_be_the_only_lock_without_sites(self):
        load_config(None, [*BASE, "tigon.sites=none", "locks.include=tigon_baseline"])
        load_config(None, [*BASE, "tigon.sites=none", "locks.include=tigon_baseline,uninjected"])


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
        # Failed the 2026-11-23 check, passed the newest one after its fences were added.
        self.assertEqual(flag(get_command(run, "dijkstra_nonatomic_sleeper", threads=4), "-F"), "0")
        self.assertEqual(flag(get_command(run, "hbo", threads=4), "-F"), "0")       # likewise, its hang
        # Retired locks whose newest recorded check is a failure.
        self.assertTrue(shim.shim_fence("mcs_local", "auto"))                       # missing fences
        self.assertTrue(shim.shim_fence("threadlocal_ticket", "auto"))              # hangs
        self.assertEqual(flag(get_command(run, "umwait", threads=4), "-F"), "1")    # never checked
        forced = tigon_run("locks.include=ticket", "tigon.shim_fence=on")
        self.assertEqual(flag(get_command(forced, "ticket", threads=4), "-F"), "1")
        off = tigon_run("locks.include=ticket", "tigon.shim_fence=off")
        self.assertEqual(flag(get_command(off, "umwait", threads=4), "-F"), "0")

    def test_uninjected_runs_tigon_without_the_shim(self):
        run = tigon_run("locks.include=uninjected", "tigon.sites=btree")
        command = get_command(run, "uninjected", threads=4)
        self.assertEqual(command[:2], ["env", "TIGON_LOCK_SITES=btree"])
        self.assertNotIn("./scripts/with_lock.sh", command)
        self.assertTrue(command[2].endswith("apps/tigon_db_bench/bench_ycsb"))

    def test_tigon_baseline_runs_tigon_as_written_whatever_the_sites(self):
        run = tigon_run("locks.include=ticket,tigon_baseline", "tigon.sites=latch,btree")
        command = get_command(run, "tigon_baseline", threads=4)
        self.assertEqual(command[:2], ["env", "TIGON_LOCK_SITES=none"])
        self.assertNotIn("./scripts/with_lock.sh", command)
        self.assertIn("--threads=4", command)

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


class SitePathTests(unittest.TestCase):
    """The shim's path to a registered mutex's lock, named after "@" in a lock entry."""

    def test_a_bare_name_is_auto_inline_where_the_lock_fits(self):
        self.assertEqual(shim.split_lock("exp_spin@wrapper"), ("exp_spin", "wrapper"))
        self.assertEqual(shim.split_lock("ticket"), ("ticket", None))
        self.assertEqual(shim.site_path("ticket"), "auto")
        self.assertEqual(shim.site_path("exp_spin"), "auto")
        self.assertEqual(shim.resolved_site_path("exp_spin"), "inline")
        self.assertEqual(shim.resolved_site_path("exp_spin@direct"), "direct")
        self.assertEqual(shim.resolved_site_path("hard_spin@auto"), "inline")
        self.assertEqual(shim.resolved_site_path("ticket@auto"), "colocated")
        self.assertEqual(shim.resolved_site_path("ticket"), "colocated")
        self.assertEqual(shim.resolved_site_path("ticket@direct"), "direct")
        self.assertEqual(shim.resolved_site_path("exp_hard_spin@inline"), "inline")
        self.assertEqual(shim.resolved_site_path("mcs@colocated"), "colocated")
        self.assertEqual(shim.resolved_site_path("bakery@wrapper"), "wrapper")

    def test_site_paths_are_validated(self):
        load_config(None, [*BASE, "locks.include=exp_spin@wrapper,ticket@direct,hard_spin@inline,"
                                  "mcs@colocated,bakery@colocated,tigon_baseline"])
        for locks, message in [
            ("ticket@inline", "cannot live inside a pthread_mutex_t"),
            ("exp_spin@sometimes", "names site path 'sometimes'"),
            ("uninjected@direct", "injects no lock"),
        ]:
            with self.subTest(locks=locks), self.assertRaisesRegex(ConfigError, message):
                load_config(None, [*BASE, f"locks.include={locks}"])
        with self.assertRaisesRegex(ConfigError, "only applies to the Tigon benches"):
            load_config(None, ["bench=max", "locks.include=ticket@direct"])

    def test_the_shim_gets_the_library_lock_and_the_path(self):
        run = tigon_run("locks.include=exp_spin@wrapper,ticket", "tigon.sites=latch")
        command = get_command(run, "exp_spin@wrapper", threads=4)
        self.assertEqual(flag(command, "-P"), "wrapper")
        self.assertEqual(command[command.index("-F") + 2], "exp_spin")
        self.assertEqual(flag(command, "-F"), "0")   # exp_spin passed the fence-free check
        self.assertEqual(flag(get_command(run, "ticket", threads=4), "-P"), "auto")
        # Each entry is its own lock in the results.
        self.assertIn("exp_spin@wrapper-tigon_ycsb", get_data_file_name(run, "exp_spin@wrapper", 0, threads=4))

    @shared_state
    def test_a_lock_that_cannot_be_injected_is_refused_on_every_path(self):
        run = tigon_run("locks.include=ticket@direct,clh@wrapper", "tigon.sites=latch")
        self.assertEqual(run.mutex_names, ["ticket@direct"])
        self.assertIn("class-level", run.refused_locks["clh@wrapper"])


class InstanceTests(unittest.TestCase):
    def test_no_registered_lock_shares_state_between_instances(self):
        self.assertEqual(shim._instance_state(), {})
        run = tigon_run("locks.include=ticket,clh,anderson,hclh,ttas", "tigon.sites=latch,btree")
        self.assertEqual(run.mutex_names, ["ticket", "clh", "anderson", "hclh", "ttas"])
        self.assertEqual(run.refused_locks, {})

    @shared_state
    def test_locks_whose_instances_share_state_are_left_out(self):
        for sites in ("latch", "btree", "latch,btree"):
            run = tigon_run("locks.include=ticket,clh,anderson", f"tigon.sites={sites}")
            self.assertEqual(run.mutex_names, ["ticket"])
            self.assertIn("class-level", run.refused_locks["clh"])
            self.assertIn("per-thread", run.refused_locks["anderson"])

    def test_the_network_locks_stay_off_the_btree_site(self):
        self.assertIsNone(shim.tigon_unusable("bitonic_bakery", ["latch"]))
        self.assertIn("B+-tree site", shim.tigon_unusable("bitonic_bakery", ["btree"]))
        self.assertIn("B+-tree site", shim.tigon_unusable("periodic_cas", ["latch", "btree"]))
        self.assertIsNone(shim.tigon_unusable("wf_bitonic_bl", ["btree"]))

    def test_a_function_local_static_does_not_make_one_lock(self):
        self.assertIsNone(shim.tigon_unusable("exp_spin", ["latch", "btree"]))

    @shared_state
    def test_nothing_left_is_an_error(self):
        with self.assertRaisesRegex(ConfigError, "no lock in the selection"):
            tigon_run("locks.include=clh", "tigon.sites=latch")


class StatsTests(unittest.TestCase):
    TEXT = ("lock_name=ticket\nscope=registered\nsite_path=direct\nfence=0\nmax_threads=10\n"
            "claimed_mutexes=978\nregistered_direct=978\npeak_live_threads=8\nmax_rss_kb=123456\n"
            "site.latch.claimed=5\nsite.latch.found_held=9115\n"
            "site.btree.claimed=973\nsite.btree.trylock_busy=0\n")

    def test_parse(self):
        stats = shim.parse_stats(self.TEXT)
        self.assertEqual(stats["lock_name"], "ticket")
        self.assertEqual(stats["fence"], 0)
        self.assertEqual(stats["peak_live_threads"], 8)
        self.assertEqual(stats["site_path"], "direct")
        self.assertEqual(stats["max_rss_kb"], 123456)
        self.assertEqual(stats["sites"]["latch"], {"claimed": 5, "found_held": 9115})
        self.assertEqual(stats["sites"]["btree"]["claimed"], 973)

    @shared_state
    def test_run_json_records_the_injection_and_every_points_counters(self):
        with tempfile.TemporaryDirectory() as tmp:
            run_dir = os.path.join(tmp, "run")
            run = tigon_run("locks.include=ticket,clh,uninjected", "tigon.sites=latch,btree",
                            run_dir=run_dir)
            record = RunRecord(run)
            with self.assertLogs("scripts.logger", level="WARNING"):
                record.start()
            os.makedirs(run.logs_folder, exist_ok=True)
            data_file = get_data_file_name(run, "ticket", 0, threads=4)
            with open(shim.stats_path(run.logs_folder, data_file), "w") as handle:
                handle.write(self.TEXT)
            tigon_stats.save(tigon_stats.parse(TigonSummaryTests.OUTPUT), tigon_stats.path(run.logs_folder, data_file))
            record.finish("complete")
            data = read_record(run_dir)
            with open(os.path.join(run_dir, tigon_stats.CSV_FILE)) as handle:
                rows = list(__import__("csv").DictReader(handle))
        injection = data["tigon_injection"]
        self.assertEqual(injection["sites"], ["latch", "btree"])
        self.assertEqual(injection["shim_scope"], "registered")
        self.assertIn("clh", injection["refused_locks"])
        self.assertEqual(injection["locks"]["ticket"]["shim_fence"], False)
        self.assertEqual(injection["locks"]["ticket"]["fence_check"]["result"], "passed")
        self.assertEqual(injection["locks"]["uninjected"], {"injected": False, "sites": ["latch", "btree"]})
        self.assertEqual(injection["locks"]["ticket"]["site_path"], "auto")
        self.assertEqual(injection["locks"]["ticket"]["site_path_taken"], "colocated")
        point = data["shim_stats"][os.path.basename(data_file)]
        self.assertEqual(point["sites"]["btree"]["claimed"], 973)
        tigon = data["tigon_stats"][os.path.basename(data_file)]
        self.assertEqual(tigon["aborts_per_s"]["lock"], 2244.75)
        self.assertEqual(len(rows), 1)
        self.assertEqual((rows[0]["lock"], rows[0]["threads"], rows[0]["rep"]), ("ticket", "4", "0"))
        self.assertEqual(rows[0]["latch_contended"], "400")
        self.assertEqual(rows[0]["shim_latch_found_held"], "9115")
        self.assertEqual(rows[0]["shim_site_path"], "direct")
        self.assertEqual(rows[0]["shim_max_rss_kb"], "123456")
        self.assertEqual(rows[0]["shim_registered_colocated"], "")
        json.dumps(data)

    def test_a_colocated_point_that_colocated_nothing_is_flagged(self):
        with tempfile.TemporaryDirectory() as tmp:
            run_dir = os.path.join(tmp, "run")
            run = tigon_run("locks.include=ticket@colocated", "tigon.sites=latch", run_dir=run_dir)
            record = RunRecord(run)
            record.start()
            os.makedirs(run.logs_folder, exist_ok=True)
            data_file = get_data_file_name(run, "ticket@colocated", 0, threads=4)
            text = self.TEXT.replace("site_path=direct", "site_path=colocated")
            with open(shim.stats_path(run.logs_folder, data_file), "w") as handle:
                handle.write(text + "registered_colocated=0\ncolocated_bytes=112\n")
            with self.assertLogs("scripts.logger", level="WARNING") as logs:
                record.finish("complete")
        self.assertIn("patches/0004", "\n".join(logs.output))


class TigonSummaryTests(unittest.TestCase):
    OUTPUT = (
        "I1129 coordinator.h:310] commit: 1000 abort: 50 (10/40/0), persistence latency 0\n"
        "I1129 coordinator.h:348] average commit: 123456.5 abort: 2345.25 (100.5/2244.75/0), abort_rate: 0.0178, "
        "network size: 0, avg network size: 0\n"
        "site_stats: sites=latch,btree measured_s=4.000 latch.acquisitions=4000 latch.contended=400 "
        "btree.write_locks=100 btree.lock_waits=25 btree.upgrade_failures=3 btree.restarts=30\n"
    )

    def test_parse(self):
        summary = tigon_stats.parse(self.OUTPUT)
        self.assertEqual(summary["commits_per_s"], 123456.5)
        self.assertEqual(summary["aborts_per_s"], {"total": 2345.25, "no_retry": 100.5, "lock": 2244.75,
                                                   "read_validation": 0.0})
        self.assertEqual(summary["abort_rate"], 0.0178)
        sites = summary["site_stats"]
        self.assertEqual(sites["sites_on"], "latch,btree")
        self.assertEqual(sites["measured_s"], 4.0)
        self.assertEqual(sites["latch"]["contended"], 400)
        self.assertAlmostEqual(sites["latch"]["contended_share"], 0.1)
        self.assertEqual(sites["btree"]["restarts"], 30)
        self.assertAlmostEqual(sites["btree"]["lock_waits_per_write_lock"], 0.25)
        self.assertEqual(tigon_stats.parse("nothing here"), {})

    # Tigon prints its rates as C++ doubles: a million or more has an exponent.
    FAST_OUTPUT = (
        "I1130 Coordinator.h:362] average commit: 1.23457e+06 abort: 15000 (0/15000/0), abort_rate: 0.012, "
        "network size: 0\n"
        "I1130 Coordinator.h:631] Global Stats: total_commit: 1.23457e+06 total_size_index_usage: 0\n"
    )

    def test_a_rate_of_a_million_or_more_keeps_its_exponent(self):
        from scripts.runner import _parse_tigon_output_to_csv
        self.assertEqual(tigon_stats.parse(self.FAST_OUTPUT)["commits_per_s"], 1234570.0)
        rows = [line.split(",") for line in _parse_tigon_output_to_csv(b"", self.FAST_OUTPUT.encode(), 4, 5).decode().splitlines()]
        self.assertEqual(len(rows), 4)
        self.assertEqual({row[1] for row in rows}, {"5.000000"})
        # rate x seconds in all, so the plots' sum / seconds is the rate
        self.assertEqual(sum(int(row[2]) for row in rows), 1234570 * 5)

    def test_the_global_total_commit_is_a_rate_too(self):
        from scripts.runner import _parse_tigon_output_to_csv
        csv = _parse_tigon_output_to_csv(b"Global Stats: total_commit: 2.5e+06 total_usage: 0\n", b"", 2, 4).decode()
        self.assertEqual(csv, "0,4.000000,5000000\n1,4.000000,5000000\n")
        self.assertEqual(_parse_tigon_output_to_csv(b"", b"no summary", 2, 4).decode(), "0,4.000000,0\n1,4.000000,0\n")

    def test_repair_rewrites_old_counts_from_the_saved_summaries(self):
        with tempfile.TemporaryDirectory() as tmp:
            run_dir = os.path.join(tmp, "suite", "dram", "ycsb-uniform-sites-latch")
            os.makedirs(os.path.join(run_dir, "raw"))
            os.makedirs(os.path.join(run_dir, "logs"))
            stem = "tigon_baseline-tigon_ycsb-sites-latch-throughput-rep0-threads=4"
            with open(os.path.join(run_dir, "raw", stem + ".csv"), "w") as handle:
                handle.write("0,5.000000,1\n1,5.000000,0\n2,5.000000,0\n3,5.000000,0\n")   # 1.23457e+06 read as 1
            tigon_stats.save(tigon_stats.parse(self.FAST_OUTPUT), os.path.join(run_dir, "logs", stem + tigon_stats.SUFFIX))
            stem2 = "ticket-tigon_ycsb-sites-latch-throughput-rep0-threads=4"
            with open(os.path.join(run_dir, "raw", stem2 + ".csv"), "w") as handle:
                handle.write("0,5.000000,3\n")
            tigon_stats.save({}, os.path.join(run_dir, "logs", stem2 + tigon_stats.SUFFIX))
            self.assertEqual(tigon_stats.repair_counts(os.path.join(tmp, "suite")), (1, 1))
            with open(os.path.join(run_dir, "raw", stem + ".csv")) as handle:
                rows = [line.split(",") for line in handle.read().splitlines()]
            self.assertEqual(len(rows), 4)
            self.assertEqual(sum(int(row[2]) for row in rows), 1234570 * 5)
            with open(os.path.join(run_dir, "raw", stem2 + ".csv")) as handle:
                self.assertEqual(handle.read(), "0,5.000000,3\n")
            # repairing twice changes nothing
            self.assertEqual(tigon_stats.repair_counts(run_dir), (1, 1))

    def test_the_runner_saves_each_points_summary(self):
        from unittest.mock import patch
        import subprocess as sp
        from scripts.runner import _run_command_to_csv
        run = tigon_run("locks.include=ticket", "tigon.sites=latch")
        with tempfile.TemporaryDirectory() as tmp:
            target = os.path.join(tmp, "point.tigon.json")
            done = sp.CompletedProcess([], 0, stdout=b"total_commit: 99\n", stderr=self.OUTPUT.encode())
            with patch("scripts.runner.subprocess.run", return_value=done):
                _run_command_to_csv(run, ["x"], 10, threads=2, seconds=5, tigon_summary_file=target)
            with open(target) as handle:
                self.assertEqual(json.load(handle)["site_stats"]["btree"]["write_locks"], 100)


class SuiteTests(unittest.TestCase):
    def test_the_sites_suite_runs_each_site_alone_and_together_with_the_baseline(self):
        suite = load_suite(str(ROOT / "experiments" / "suites" / "tigon_sites.toml"))
        names = [run.key for run in suite.runs]
        for name in ["ycsb-sites-latch-zipf-0", "ycsb-sites-btree-zipf-0.99", "ycsb-sites-latch+btree-zipf-0",
                     "tpcc-sites-btree-partition_ratio-quarter", "tpcc-sites-latch-partition_ratio-threads"]:
            self.assertIn(name, names)
        self.assertEqual(len(names), 12)
        self.assertTrue(all("tigon_baseline" in run.cfg.locks.include for run in suite.runs))

    def test_the_cxl_matrix_runs_every_site_set_in_both_environments(self):
        suite = load_suite(str(ROOT / "experiments" / "suites" / "tigon_cxl.toml"))
        names = [run.key for run in suite.runs]
        self.assertEqual(len(names), 36)
        for env in ("dram", "cxl"):
            for workload in ("ycsb-uniform", "ycsb-hot", "ycsb-index", "tpcc-neworder", "tpcc-payment", "tpcc-mixed"):
                for sites in ("latch", "btree", "latch+btree"):
                    self.assertIn(f"{env}/{workload}-sites-{sites}", names)
        for run in suite.runs:
            locks = run.cfg.locks.include
            self.assertTrue({"tigon_baseline", "uninjected", "cpp_std"} <= set(locks), run.key)
            self.assertEqual(run.cfg.plot.speedup, "tigon_baseline")
            self.assertEqual(run.cfg.memory.placement, "process")

    def test_the_shim_paths_suite_runs_each_lock_on_each_path_beside_the_references(self):
        suite = load_suite(str(ROOT / "experiments" / "suites" / "shim_paths.toml"))
        names = [run.key for run in suite.runs]
        self.assertEqual(len(names), 9)
        self.assertIn("cxl/tpcc-neworder", names)
        self.assertNotIn("dram/tpcc-neworder", names)
        for run in suite.runs:
            locks = run.cfg.locks.include
            self.assertTrue({"tigon_baseline", "uninjected", "hard_spin", "hard_spin@direct", "hard_spin@wrapper",
                             "exp_spin", "exp_spin@direct", "exp_spin@wrapper"} <= set(locks))
            for lock in ("ticket", "mcs", "bakery", "cpp_std"):
                self.assertIn(f"{lock}@direct", locks)
                self.assertIn(f"{lock}@wrapper", locks)
            self.assertEqual(run.cfg.plot.speedup, "tigon_baseline")

    def test_the_colocated_suite_pairs_each_lock_direct_and_colocated(self):
        suite = load_suite(str(ROOT / "experiments" / "suites" / "shim_colocated.toml"))
        names = [run.key for run in suite.runs]
        self.assertIn("cxl/ycsb-uniform", names)
        self.assertIn("cxl/tpcc-neworder", names)
        self.assertNotIn("dram/tpcc-neworder", names)
        for run in suite.runs:
            locks = run.cfg.locks.include
            self.assertTrue({"tigon_baseline", "uninjected", "exp_spin", "exp_spin@direct",
                             "exp_spin@colocated"} <= set(locks))
            for lock in ("ticket", "mcs", "bakery", "cpp_std"):
                self.assertIn(f"{lock}@direct", locks)
                self.assertIn(f"{lock}@colocated", locks)
            self.assertEqual(run.cfg.tigon.sites, ["latch"])
            self.assertEqual(run.cfg.plot.speedup, "tigon_baseline")


if __name__ == "__main__":
    unittest.main()
