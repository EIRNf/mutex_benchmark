"""Self-describing run folders.

Every run writes two files beside its data:

  config.toml  the fully resolved ExperimentConfig. Re-running it (with
               ``python -m scripts run config.toml``) repeats the experiment
               in a new folder; ``python -m scripts plot <dir>`` re-plots this
               one without any flags.
  run.json     what actually happened: status (running / complete / failed /
               interrupted), timing, the command, git and host details, the
               resolved lock list, the build's configured compiler flags, the
               max benchmark's workload (added work, warmup, pinning with the
               CPU order and topology), Tigon's lock injection (sites, the
               shim's settings per lock, and each point's shim counters),
               and how many of the expected data points were written, with
               the reason each missing one failed.
"""

from __future__ import annotations

import json
import os
import platform
import shlex
import shutil
import socket
import subprocess
import sys
from datetime import datetime, timezone

from . import shim, tigon_stats
from .logger import logger
from .config import CONFIG_FILE, RECORD_FILE, TIGON_BASELINE_LOCK, UNINJECTED_LOCK, run_work_tag, to_toml
from .runner import failure_note_path, get_data_file_name, placement_tag

_MAX_LISTED_MISSING = 50

# Set by the suite runner for each run it starts: JSON naming the suite, the
# run's key and its environment (including any CXL latency setting), which
# run.json records under "suite".
SUITE_CONTEXT_ENV = "MUTEX_BENCH_SUITE_CONTEXT"


def utc_now() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _capture(command, timeout=10) -> str | None:
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
    except (OSError, subprocess.SubprocessError):
        return None
    return result.stdout.strip() if result.returncode == 0 else None


def command_line() -> str:
    """The invoking command, with `python -m` module runs shown as such."""
    argv = list(sys.argv)
    script = argv[0].replace(os.sep, "/") if argv else ""
    for suffix, module in (("scripts/__main__.py", "scripts"), ("scripts/main.py", "scripts.main")):
        if script.endswith(suffix):
            argv = ["-m", module, *argv[1:]]
            break
    return " ".join(shlex.quote(arg) for arg in [sys.executable, *argv])


def git_info(path: str = ".") -> dict | None:
    commit = _capture(["git", "-C", path, "rev-parse", "HEAD"])
    if commit is None:
        return None
    status = _capture(["git", "-C", path, "status", "--porcelain", "--untracked-files=no"])
    return {
        "commit": commit,
        "branch": _capture(["git", "-C", path, "rev-parse", "--abbrev-ref", "HEAD"]),
        "dirty": bool(status),
    }


def _read_text(path: str) -> str | None:
    try:
        with open(path, encoding="utf-8") as handle:
            return handle.read().strip()
    except OSError:
        return None


def host_info() -> dict:
    info = {
        "hostname": socket.gethostname(),
        "platform": platform.platform(),
        "python": platform.python_version(),
    }
    if shutil.which("numactl"):
        info["numactl_hardware"] = _capture(["numactl", "--hardware"])
    # What makes timings drift (Linux; absent elsewhere): other load when the
    # run started, the CPU frequency governor, turbo/boost, SMT.
    loadavg = _read_text("/proc/loadavg")
    if loadavg is not None:
        info["loadavg"] = loadavg
    for key, path in (
        ("cpu_governor", "/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"),
        ("cpu_boost", "/sys/devices/system/cpu/cpufreq/boost"),
        ("intel_no_turbo", "/sys/devices/system/cpu/intel_pstate/no_turbo"),
        ("smt_active", "/sys/devices/system/cpu/smt/active"),
    ):
        value = _read_text(path)
        if value is not None:
            info[key] = value
    return info


def expected_data_files(run) -> list[str]:
    """Every CSV path the run should produce."""
    paths = []
    for rep in range(run.n_program_iterations):
        if run.iter:
            for value in run.iter_values:
                for mutex_name in run.mutex_names:
                    paths.append(get_data_file_name(
                        run, mutex_name, rep, **{run.iter_variable_name: value}
                    ))
        else:
            for mutex_name in run.mutex_names:
                paths.append(get_data_file_name(run, mutex_name, rep))
    return paths


def _failure_reason(run, path: str) -> str | None:
    """The first line of a missing point's failure note, if the runner left one."""
    try:
        with open(failure_note_path(run.logs_folder, path), encoding="utf-8") as handle:
            return handle.readline().strip() or None
    except OSError:
        return None


def data_point_summary(run) -> dict:
    expected = expected_data_files(run)
    missing = [
        path for path in expected
        if not (os.path.isfile(path) and os.path.getsize(path) > 0)
    ]
    summary = {"expected": len(expected), "written": len(expected) - len(missing)}
    if missing:
        summary["missing"] = [os.path.basename(path) for path in missing[:_MAX_LISTED_MISSING]]
        if len(missing) > _MAX_LISTED_MISSING:
            summary["missing_not_listed"] = len(missing) - _MAX_LISTED_MISSING
        failures = {}
        for path in missing:
            reason = _failure_reason(run, path)
            if reason is not None and len(failures) < _MAX_LISTED_MISSING:
                failures[os.path.basename(path)] = reason
        if failures:
            # Why each missing point failed: a hang, a crash, or lost updates.
            summary["failures"] = failures
    return summary


def workload_record(run) -> dict | None:
    """The max benchmark's workload as run: added work, warmup and pinning."""
    if run.bench != "max":
        return None
    swept = run.iter_variable_name if run.iter_variable_name in ("critical_ns", "noncritical_ns") else None
    record = {
        "critical_ns": "swept" if swept == "critical_ns" else run.critical_ns,
        "noncritical_ns": "swept" if swept == "noncritical_ns" else run.noncritical_ns,
        "noncritical_distribution": "uniform from 0 to twice the mean",
        # 64-byte lines the critical section writes (one word each), in lock memory
        "cs_lines": run.cs_lines,
        # locks each acquisition picks from at random (1: the one lock)
        "lock_count": run.lock_count,
        "roof": not (run.critical_ns or run.noncritical_ns or run.cs_lines or run.lock_count > 1 or swept),
        "warmup_s": run.warmup_seconds,
        "pin": run.pin,
        # true: the benchmark fenced the critical section itself, which hides a lock's
        # missing acquire/release fences; null: a run from before the setting (it did)
        "cs_fence": run.cs_fence,
        "tag": run_work_tag(run.cfg) or None,
    }
    if run.critical_delay != -1 or run.noncritical_delay != -1:
        record["legacy_delay_iterations"] = {
            "critical": None if run.critical_delay == -1 else run.critical_delay,
            "noncritical": None if run.noncritical_delay == -1 else run.noncritical_delay,
        }
    return record


def tigon_injection_record(run) -> dict | None:
    """Where Tigon met the lock under test, and the shim's settings for each lock."""
    if not run.bench.startswith("tigon") or run.tigon_sites is None:
        return None
    policy = run.tigon_shim_fence or "auto"
    locks = {}
    for lock in run.mutex_names:
        if lock == UNINJECTED_LOCK:
            locks[lock] = {"injected": False, "sites": list(run.tigon_sites)}
            continue
        if lock == TIGON_BASELINE_LOCK:
            locks[lock] = {"injected": False, "sites": ["none"]}
            continue
        locks[lock] = {
            "injected": True,
            "lock": shim.base_lock(lock),
            # How each registered mutex reaches the lock (MUTEX_SHIM_SITE_PATH):
            # asked for, and what the shim takes. A record without it is from
            # before 2026-12-01, when every lock went through the wrapper.
            "site_path": shim.site_path(lock),
            "site_path_taken": shim.resolved_site_path(lock),
            # true: the shim adds a full fence after each acquisition and before
            # each release, which hides the lock's own missing fences
            "shim_fence": shim.shim_fence(lock, policy),
            "fence_check": shim.fence_check(lock),
        }
    return {
        "sites": list(run.tigon_sites),
        # In the lock selection but left out: they cannot be many independent locks.
        "refused_locks": dict(run.refused_locks),
        "shim_scope": "registered",
        "shim_max_threads": f"threads + {shim.EXTRA_THREADS}",
        "shim_fence_policy": policy,
        "locks": locks,
    }


def pinning_record(run) -> dict | None:
    """The CPU order threads are pinned in, and the topology it came from."""
    if run.pin == "none":
        return None
    from .topology import TopologyError, host_cpu_order, host_cpus
    try:
        return {
            "mode": run.pin,
            "order": host_cpu_order(run.pin),
            "topology_columns": ["cpu", "package", "core", "smt", "node"],
            "topology": [cpu.as_list() for cpu in host_cpus()],
        }
    except TopologyError as exc:
        return {"mode": run.pin, "error": str(exc)}


class RunRecord:
    """Writes config.toml once and keeps run.json current for one run folder."""

    def __init__(self, run):
        self.run_dir = run.run_dir
        self.record_path = os.path.join(self.run_dir, RECORD_FILE)
        self.data: dict = {}
        self._run = run
        self._cfg = run.cfg

    def start(self):
        os.makedirs(self.run_dir, exist_ok=True)
        with open(os.path.join(self.run_dir, CONFIG_FILE), "w", encoding="utf-8") as handle:
            handle.write(to_toml(self._cfg))
        self.data = {
            "name": self._cfg.name,
            "status": "running",
            "started_utc": utc_now(),
            "finished_utc": None,
            "command": command_line(),
            "data_folder": self._run.data_folder,
            "plots_folder": self._run.figs_folder,
            "logs_folder": self._run.logs_folder,
            "locks": list(self._run.mutex_names),
            "placement": {
                "mode": self._run.placement,
                "node": self._run.numa_node,
                "nodes": list(self._run.numa_nodes) if self._run.numa_nodes else None,
                "tag": placement_tag(self._run) or None,
            },
            "git": git_info(),
            "host": host_info(),
        }
        workload = workload_record(self._run)
        if workload is not None:
            self.data["workload"] = workload
        pinning = pinning_record(self._run)
        if pinning is not None:
            self.data["pinning"] = pinning
        if self._cfg.is_tigon:
            self.data["tigon_submodule"] = git_info("apps/tigon_db_bench/tigon")
            # Tigon's allocator backend; null means unset, which Tigon treats as "mmap".
            self.data["cxlalloc_backend"] = os.environ.get("CXLALLOC_BACKEND") or None
            injection = tigon_injection_record(self._run)
            if injection is not None:
                self.data["tigon_injection"] = injection
            for lock, reason in self._run.refused_locks.items():
                logger.warning("Left out of this Tigon run: %s: %s", lock, reason)
        suite = _suite_context()
        if suite is not None:
            self.data["suite"] = suite
        self._write()

    def update(self, **fields):
        self.data.update(fields)
        self._write()

    def finish(self, status: str, error: str | None = None):
        self.data["status"] = status
        self.data["finished_utc"] = utc_now()
        if error is not None:
            self.data["error"] = error
        self.data["data_points"] = data_point_summary(self._run)
        if self._cfg.is_tigon:
            # Per point (by data file): claims and acquisitions per site, how
            # many acquisitions found the lock held, the shim's settings. From
            # the shim, so for injected locks only, and loading included.
            stats = shim.collect_stats(self._run.logs_folder)
            if stats:
                self.data["shim_stats"] = stats
                _warn_uncolocated(stats)
            # Per point: Tigon's commits and aborts by cause, and each site's
            # contention, over the measured seconds, for every lock including
            # the pseudo-locks (scripts/tigon_stats.py). Also as a table.
            summaries = tigon_stats.collect(self._run.logs_folder)
            if summaries:
                self.data["tigon_stats"] = summaries
                if self.run_dir:
                    table = os.path.join(self.run_dir, tigon_stats.CSV_FILE)
                    tigon_stats.write_csv(table, summaries, stats)
                    self.data["tigon_stats_table"] = table
        self._write()

    def _write(self):
        write_json_atomic(self.record_path, self.data)


def _warn_uncolocated(stats: dict) -> None:
    """Flag points that took site path colocated, with the latch site on, but
    co-located nothing: a Tigon built without patch 0004 never offers the shim
    storage, and every latch then quietly goes direct. (A B+-tree-only run
    co-locates nothing by design: node mutexes get no storage.)"""
    for point, values in sorted(stats.items()):
        latch_claimed = values.get("sites", {}).get("latch", {}).get("claimed", 0)
        if (values.get("site_path") == "colocated" and latch_claimed
                and not values.get("registered_colocated")):
            logger.warning("%s: site path colocated, but no latch was co-located (is Tigon built "
                           "with apps/tigon_db_bench/patches/0004?); its latches went direct", point)


def write_json_atomic(path: str, data) -> None:
    """Write JSON so readers never see a half-written file."""
    tmp_path = path + ".tmp"
    with open(tmp_path, "w", encoding="utf-8") as handle:
        json.dump(data, handle, indent=2)
        handle.write("\n")
    os.replace(tmp_path, path)


def read_json(path: str) -> dict | None:
    try:
        with open(path, encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, json.JSONDecodeError):
        return None
    return data if isinstance(data, dict) else None


def _suite_context() -> dict | None:
    raw = os.environ.get(SUITE_CONTEXT_ENV)
    if not raw:
        return None
    try:
        context = json.loads(raw)
    except ValueError:
        return None
    return context if isinstance(context, dict) else None


def read_record(run_dir: str) -> dict | None:
    return read_json(os.path.join(run_dir, RECORD_FILE))
