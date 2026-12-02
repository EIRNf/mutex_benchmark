import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from scripts.builder import verify_build_matches
from scripts.config import (
    ConfigError,
    RunPaths,
    config_from_toml,
    load_config,
)
from scripts.main import run_configured
from scripts.rundir import expected_data_files
from scripts.runner import get_command
from scripts.settings import resolve_run

ROOT = Path(__file__).resolve().parents[1]

SWEEP = """
name = "sweep-test"
bench = "max"
capture = "throughput"
seconds = 1
repetitions = 1
[locks]
include = ["spin", "ticket"]
[sweep]
var = "threads"
start = 1
stop = 2
step = 1
[plot]
layout = "faceted"
"""


def write_csv(path, rows=((0, 1.0, 1000), (1, 1.0, 1200))):
    with open(path, "w", encoding="utf-8") as handle:
        handle.writelines(f"{a},{b},{c}\n" for a, b, c in rows)


class RunPathsTests(unittest.TestCase):
    def test_new_run_folder_layout(self):
        with tempfile.TemporaryDirectory() as root:
            paths = RunPaths.for_new_run("demo", root=root)
            self.assertRegex(os.path.basename(paths.run_dir), r"^\d{8}T\d+-demo$")
            self.assertEqual(paths.data, os.path.join(paths.run_dir, "raw"))
            self.assertEqual(paths.plots, os.path.join(paths.run_dir, "plots"))
            self.assertFalse(paths.reuse)

    def test_new_run_refuses_to_overwrite_a_recorded_run(self):
        with tempfile.TemporaryDirectory() as run_dir:
            # A prepared folder (config.toml only, as a suite leaves it) is fine...
            Path(run_dir, "config.toml").write_text("", encoding="utf-8")
            self.assertEqual(RunPaths.for_new_run("demo", run_dir).run_dir, run_dir)
            # ...but a started run (run.json) is never overwritten.
            Path(run_dir, "run.json").write_text("{}", encoding="utf-8")
            with self.assertRaisesRegex(ConfigError, "already holds a run"):
                RunPaths.for_new_run("demo", run_dir)

    def test_legacy_reuse_of_default_folder_finds_newest_run_with_data(self):
        with tempfile.TemporaryDirectory() as root:
            for name in ("20260101T000000000001", "20260102T000000000001", "20260103T000000000001", "figs"):
                os.makedirs(os.path.join(root, name))
            write_csv(os.path.join(root, "20260101T000000000001", "a.csv"))
            write_csv(os.path.join(root, "20260102T000000000001", "a.csv"))
            # 20260103 is newer but empty (e.g. an aborted run), so it is skipped.
            paths = RunPaths.legacy(root, "logs", reuse=True, default_root=root)
            self.assertEqual(paths.data, os.path.join(root, "20260102T000000000001"))
            self.assertTrue(paths.reuse)
            self.assertIsNone(paths.run_dir)

    def test_legacy_reuse_without_runs_is_an_error(self):
        with tempfile.TemporaryDirectory() as root:
            with self.assertRaisesRegex(ConfigError, "no previous runs"):
                RunPaths.legacy(root, "logs", reuse=True, default_root=root)

    def test_legacy_new_run_and_explicit_folder(self):
        paths = RunPaths.legacy("data/generated", "data/logs", reuse=False, default_root="data/generated")
        self.assertRegex(paths.data, r"^data/generated/\d{8}T\d+$")
        self.assertEqual(paths.plots, "data/generated/figs")
        self.assertEqual(paths.run_dir, paths.data)  # config.toml sits beside the CSVs
        explicit = RunPaths.legacy("out/raw", "out/logs", reuse=False, default_root="data/generated")
        self.assertEqual((explicit.data, explicit.plots), ("out/raw", "out/figs"))

    def test_existing_run_detects_layout(self):
        with tempfile.TemporaryDirectory() as tmp:
            new_style = os.path.join(tmp, "run")
            os.makedirs(os.path.join(new_style, "raw"))
            Path(new_style, "config.toml").write_text("", encoding="utf-8")
            self.assertEqual(RunPaths.for_existing_run(new_style).data, os.path.join(new_style, "raw"))

            flat = os.path.join(tmp, "flat")
            os.makedirs(flat)
            Path(flat, "config.toml").write_text("", encoding="utf-8")
            paths = RunPaths.for_existing_run(flat)
            self.assertEqual(paths.data, flat)
            self.assertEqual(paths.plots, os.path.join(tmp, "figs"))

            with self.assertRaisesRegex(ConfigError, "has no config.toml"):
                RunPaths.for_existing_run(tmp)


@patch("scripts.main.init_logger", lambda run: None)
@patch("scripts.main.build", lambda *args, **kwargs: None)
@patch("scripts.main.verify_build_matches", lambda *args, **kwargs: ["-std=c++20"])
class RunRecordTests(unittest.TestCase):
    def start_run(self, tmp):
        cfg = config_from_toml(SWEEP)
        paths = RunPaths.for_new_run(cfg.name, os.path.join(tmp, "run"))
        return resolve_run(cfg, paths, skip_build=False), paths

    def record(self, paths):
        with open(os.path.join(paths.run_dir, "run.json"), encoding="utf-8") as handle:
            return json.load(handle)

    def test_completed_run_is_self_describing(self):
        with tempfile.TemporaryDirectory() as tmp:
            run, paths = self.start_run(tmp)
            expected = expected_data_files(run)
            with patch("scripts.main._dispatch", lambda run: write_csv(expected[0])):
                run_configured(run)

            self.assertEqual(load_config(os.path.join(paths.run_dir, "config.toml")), run.cfg)
            record = self.record(paths)
            self.assertEqual(record["status"], "complete")
            self.assertEqual(record["locks"], ["spin", "ticket"])
            self.assertEqual(record["placement"]["mode"], "none")
            self.assertEqual(record["build"], {"dir": "build", "cpp_args": ["-std=c++20"], "skipped": False})
            self.assertEqual(record["data_points"]["expected"], 4)  # 2 locks x 2 thread counts
            self.assertEqual(record["data_points"]["written"], 1)
            self.assertEqual(len(record["data_points"]["missing"]), 3)
            self.assertIsNotNone(record["finished_utc"])

    def test_failed_run_records_the_error(self):
        def boom(run):
            raise RuntimeError("benchmark exploded")

        with tempfile.TemporaryDirectory() as tmp:
            run, paths = self.start_run(tmp)
            with patch("scripts.main._dispatch", boom), self.assertRaises(RuntimeError):
                run_configured(run)
            record = self.record(paths)
            self.assertEqual(record["status"], "failed")
            self.assertIn("benchmark exploded", record["error"])

    def test_interrupted_run_is_marked(self):
        def interrupt(run):
            raise KeyboardInterrupt

        with tempfile.TemporaryDirectory() as tmp:
            run, paths = self.start_run(tmp)
            with patch("scripts.main._dispatch", interrupt), self.assertRaises(KeyboardInterrupt):
                run_configured(run)
            self.assertEqual(self.record(paths)["status"], "interrupted")

    def benchmark(self, crash):
        """A fake subprocess.run: CSV output, or a SIGSEGV for the points crash() picks."""
        real_run = subprocess.run

        def fake_run(command, **kwargs):
            if not command[0].endswith("_bench"):  # git and other bookkeeping
                return real_run(command, **kwargs)
            lock, threads = command[1], int(command[2])
            if crash(lock, threads):
                return subprocess.CompletedProcess(command, -11, b"", b"starting\nSegmentation fault\n")
            rows = "".join(f"{t},1.0,1000\n" for t in range(threads))
            return subprocess.CompletedProcess(command, 0, rows.encode(), b"")
        return patch("scripts.runner.subprocess.run", fake_run)

    def quiet_run(self, tmp):
        cfg = config_from_toml(SWEEP, ["plot.layout=none"])
        paths = RunPaths.for_new_run(cfg.name, os.path.join(tmp, "run"))
        return resolve_run(cfg, paths, skip_build=False), paths

    def test_a_failed_benchmark_execution_skips_only_its_point(self):
        with tempfile.TemporaryDirectory() as tmp:
            run, paths = self.quiet_run(tmp)
            with self.benchmark(lambda lock, threads: (lock, threads) == ("spin", 1)), \
                    self.assertLogs("scripts.logger", level="WARNING") as logs:
                run_configured(run)

            record = self.record(paths)
            self.assertEqual(record["status"], "complete")
            self.assertEqual((record["data_points"]["written"], record["data_points"]["expected"]), (3, 4))
            self.assertEqual(record["data_points"]["missing"],
                             ["spin-max-throughput-rep0-threads=1.csv"])
            self.assertEqual(record["data_points"]["failures"],
                             {"spin-max-throughput-rep0-threads=1.csv":
                              "terminated by SIGSEGV (11): Segmentation fault"})
            self.assertEqual(record["workload"]["warmup_s"], 0.5)
            self.assertTrue(record["workload"]["roof"])
            warning = next(line for line in logs.output if "FAILED" in line)
            self.assertIn("FAILED: spin terminated by SIGSEGV (11) (threads=1, rep=0) — skipping this point",
                          warning)
            self.assertTrue(any("Segmentation fault" in line for line in logs.output))
            saved = Path(paths.logs, "spin-max-throughput-rep0-threads=1.failed.txt")
            self.assertIn("Segmentation fault", saved.read_text(encoding="utf-8"))

    def test_a_run_whose_every_execution_fails_is_failed(self):
        with tempfile.TemporaryDirectory() as tmp:
            run, paths = self.quiet_run(tmp)
            with self.benchmark(lambda lock, threads: True), self.assertLogs("scripts.logger", "WARNING"), \
                    self.assertRaisesRegex(RuntimeError, "none of the 4 benchmark executions wrote data"):
                run_configured(run)
            record = self.record(paths)
            self.assertEqual(record["status"], "failed")
            self.assertIn("first: spin (threads=1, rep=0) terminated by SIGSEGV", record["error"])


class BuildVerificationTests(unittest.TestCase):
    def build_dir(self, tmp, cpp_args):
        info = Path(tmp, "meson-info")
        info.mkdir()
        (info / "intro-buildoptions.json").write_text(
            json.dumps([{"name": "cpp_args", "value": cpp_args}]), encoding="utf-8"
        )
        return tmp

    def test_build_must_match_the_placement_mode(self):
        with tempfile.TemporaryDirectory() as tmp:
            build_dir = self.build_dir(tmp, ["-Dhardware_cxl", "-lnuma", "-std=c++20"])
            with self.assertRaisesRegex(RuntimeError, "configured with -Dhardware_cxl"):
                verify_build_matches(build_dir, hardware_cxl=False, mutex_names=["spin"], placement="none")
            cpp_args = verify_build_matches(build_dir, hardware_cxl=True, mutex_names=["spin"], placement="locks")
            self.assertIn("-Dhardware_cxl", cpp_args)

    def test_build_must_include_conditionally_compiled_locks(self):
        with tempfile.TemporaryDirectory() as tmp:
            build_dir = self.build_dir(tmp, ["-std=c++20", "-Dinc_umwait"])
            verify_build_matches(build_dir, hardware_cxl=False, mutex_names=["spin", "umwait"])
            with self.assertRaisesRegex(RuntimeError, "built without -Dinc_nsync"):
                verify_build_matches(build_dir, hardware_cxl=False, mutex_names=["umwait", "nsync"])

    def test_unconfigured_build_is_an_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaisesRegex(RuntimeError, "not a configured Meson build"):
                verify_build_matches(tmp, hardware_cxl=False, mutex_names=[])

    def test_each_placement_gets_its_own_build_folder(self):
        run = resolve_run(config_from_toml(SWEEP), skip_build=False)
        self.assertEqual(run.build_dir, "build")
        self.assertTrue(get_command(run, "spin", threads=2)[0].startswith("build/apps/"))

        cfg = config_from_toml(SWEEP, ["memory.placement=locks", "memory.node=1"])
        run = resolve_run(cfg, skip_build=False)
        self.assertEqual(run.build_dir, "build-hardware_cxl")
        self.assertTrue(get_command(run, "spin", threads=2)[0].startswith("build-hardware_cxl/apps/"))

        tigon = config_from_toml(SWEEP, ["bench=tigon_ycsb", "locks.include=mcs"])
        run = resolve_run(tigon, build_dir="/tmp/other-build", skip_build=False)
        command = get_command(run, "mcs", threads=2)
        launcher = command.index("./scripts/with_lock.sh")
        self.assertEqual(command[launcher + 1:launcher + 3], ["-b", "/tmp/other-build"])
        self.assertEqual(command[command.index("mcs") + 1], "/tmp/other-build/apps/tigon_db_bench/bench_ycsb")


class PlotCommandTests(unittest.TestCase):
    def run_cli(self, *argv):
        env = {**os.environ, "MPLBACKEND": "Agg"}
        return subprocess.run(
            [sys.executable, "-m", "scripts", *argv],
            cwd=ROOT, env=env, capture_output=True, text=True, check=False,
        )

    def test_replots_a_recorded_run_without_flags(self):
        with tempfile.TemporaryDirectory() as tmp:
            run_dir = os.path.join(tmp, "run")
            cfg = config_from_toml(SWEEP)
            paths = RunPaths.for_new_run(cfg.name, run_dir)
            os.makedirs(paths.data)
            Path(run_dir, "config.toml").write_text(SWEEP, encoding="utf-8")
            for path in expected_data_files(resolve_run(cfg, paths)):
                write_csv(path)

            result = self.run_cli("plot", run_dir, "-o", "plot.layout=combined")
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
            plots = os.listdir(os.path.join(run_dir, "plots"))
            self.assertTrue(any(name.endswith(".png") for name in plots), plots)

    def test_only_plot_settings_can_change(self):
        with tempfile.TemporaryDirectory() as run_dir:
            Path(run_dir, "config.toml").write_text(SWEEP, encoding="utf-8")
            result = self.run_cli("plot", run_dir, "-o", "seconds=3")
            self.assertEqual(result.returncode, 2)
            self.assertIn("only plot.* settings can change", result.stderr)

    def test_plot_requires_a_recorded_run(self):
        with tempfile.TemporaryDirectory() as run_dir:
            result = self.run_cli("plot", run_dir)
            self.assertEqual(result.returncode, 2)
            self.assertIn("has no config.toml", result.stderr)


if __name__ == "__main__":
    unittest.main()
