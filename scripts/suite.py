"""Experiment suites: several distinct experiments run as one unit.

A suite file (TOML) lists experiments and, optionally, the environments to
run each of them in:

    name = "placement"                 # default: the file name
    cgroup = "/sys/fs/cgroup/a/cgroup.procs"   # optional: run everything in this cgroup

    [defaults]                         # shared settings; same keys as an experiment file
    capture = "throughput"
    sweep = { var = "threads", start = 1, stop = 41, step = 4 }

    [[environments]]                   # optional; every experiment runs in each one
    name = "cxl-high"
    memory = { placement = "process", node = 1 }
    latency = "ffff"                   # CXL latency register value; needs [latency_control]

    [latency_control]
    pci = "0000:a0:00.0"               # the CXL device's PCI address on this host
    register = "0xe08.l"               # default

    [[experiments]]
    bench = "max"                      # name defaults to the bench (or the file's name)

    [[experiments]]
    file = "../tigon_ycsb.toml"        # start from an experiment file, relative to this one
    vary = { "tigon.partition_ratio" = ["threads", "half", "quarter"] }
    environments = ["cxl-high"]        # optional: run only in these environments
    sweep_max = { "cxl-high" = 25 }    # optional: end the sweep early in some environments

Each run's settings are layered: defaults < file < the entry's own keys <
vary < the environment's memory < command-line overrides. ``vary`` expands
one entry into one experiment per value (per combination for several keys).
``sweep_max`` lowers the sweep's ``stop`` for the named environments only
(never raises it), for an experiment that does not fit one environment at
the larger points: the experiment keeps its name, so ``compare`` still pairs
it across environments, and ``--list`` shows the shorter sweep as fewer
points. A command-line ``-o sweep.stop=...`` overrides it.
A max experiment's name declares its added work and pinning, however they
were set: vary = { "workload.critical_ns" = [0, 200] } gives experiments
"max" (the roof) and "max-cs200ns".

Running a suite creates data/suites/<timestamp>-<name>/ with suite.toml (the
file as given), suite.json (the plan and each run's status), suite.log
(everything the runner printed, timestamped) and one prepared run folder per
run at <environment>/<experiment>/. It builds each needed build folder once,
then runs every experiment as its own ``python -m scripts run`` process.

One run's trouble does not stop the others. A run that fails, crashes, is
killed or is interrupted with Ctrl-C is recorded, a WARNING line says so, and
the suite carries on with the next run; Ctrl-C again within a few seconds
(or SIGTERM at any time) stops the whole suite. If the CXL latency cannot be
set for an environment, that environment's runs are skipped rather than run
at the wrong latency. A suite folder can be resumed: complete runs are
skipped, and an unfinished run's folder is moved aside to <run>.attempt-N
first.
"""

from __future__ import annotations

import copy
import fnmatch
import itertools
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
import tomllib
from dataclasses import dataclass, field, fields
from difflib import get_close_matches

from .builder import build, configured_cpp_args, default_build_dir, required_cpp_args
from .config import (
    CONFIG_FILE,
    ConfigError,
    ExperimentConfig,
    apply_overrides,
    check_host,
    check_new_run,
    config_from_data,
    load_config,
    resolve_lock_names,
    set_dotted,
    sweep_values,
    tigon_warmup_seconds,
    timestamp,
    to_toml,
    with_run_defaults,
    work_tag,
)
from .rundir import (
    SUITE_CONTEXT_ENV,
    command_line,
    git_info,
    host_info,
    read_json,
    read_record,
    utc_now,
    write_json_atomic,
)
from .runner import _format_return_code

SUITES_ROOT = "./data/suites"
SUITE_FILE = "suite.toml"
SUITE_RECORD = "suite.json"
SUITE_LOG = "suite.log"
DEFAULT_LATENCY_REGISTER = "0xe08.l"

_SUITE_KEYS = ("name", "cgroup", "defaults", "environments", "experiments", "latency_control")
_ENVIRONMENT_KEYS = ("name", "memory", "latency")
_LATENCY_CONTROL_KEYS = ("pci", "register")
_NAME = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+=-]*$")
_BDF = re.compile(r"^([0-9A-Fa-f]{4}:)?[0-9A-Fa-f]{2}:[0-9A-Fa-f]{2}\.[0-7]$")
_REGISTER = re.compile(r"^(0x)?[0-9A-Fa-f]+\.[bwl]$")
_HEX_VALUE = re.compile(r"^(?:0x)?([0-9A-Fa-f]{1,8})$")
_CHILD_EXIT_GRACE_SECONDS = 30
_INTERRUPT_PAUSE_SECONDS = 5     # after a Ctrl-C'd run: time to press Ctrl-C again to stop


# --------------------------------------------------------------------------
# The plan: what a suite runs.
# --------------------------------------------------------------------------

@dataclass
class LatencyControlSpec:
    pci: str
    register: str = DEFAULT_LATENCY_REGISTER


@dataclass
class Environment:
    name: str
    memory: dict | None = None    # raw [memory] table, validated with each run
    latency: str | None = None    # hex register value without 0x; None = host setting


@dataclass
class PlannedRun:
    key: str                      # "<environment>/<experiment>", or "<experiment>"
    experiment: str
    environment: str | None
    cfg: ExperimentConfig

    @property
    def build_dir(self) -> str:
        return default_build_dir(self.cfg.memory.placement == "locks", resolve_lock_names(self.cfg.locks))


@dataclass
class Suite:
    name: str
    runs: list[PlannedRun]
    environments: list[Environment] = field(default_factory=list)
    latency_control: LatencyControlSpec | None = None
    overrides: list[str] = field(default_factory=list)
    source_text: str = ""
    cgroup: str | None = None     # cgroup.procs file the suite joins before building

    def environment(self, name: str | None) -> Environment | None:
        return next((env for env in self.environments if env.name == name), None)


def _table(value, where: str) -> dict:
    if not isinstance(value, dict):
        raise ConfigError(f"`{where}` must be a table")
    return value


def _check_keys(table: dict, allowed, prefix: str):
    for key in table:
        if key not in allowed:
            hint = get_close_matches(key, allowed, n=1)
            suggestion = f"; did you mean `{prefix}{hint[0]}`?" if hint else ""
            raise ConfigError(f"unknown suite setting `{prefix}{key}`{suggestion}")


def _check_name(name, where: str) -> str:
    if name is None:
        raise ConfigError(f"`{where}` is required")
    if not isinstance(name, str) or not _NAME.match(name):
        raise ConfigError(
            f"`{where}` must start with a letter or digit and use only letters, digits "
            f"and . _ + = -; got {name!r}"
        )
    return name


def _check_unique(names, what: str):
    seen = set()
    for name in names:
        if name in seen:
            hint = "; give one a `name`" if what == "experiment" else ""
            raise ConfigError(f"two {what}s are named {name!r}{hint}")
        seen.add(name)


def _merge(base: dict, overlay: dict) -> dict:
    """Deep-merge TOML tables; overlay wins."""
    merged = copy.deepcopy(base)
    for key, value in overlay.items():
        if isinstance(value, dict) and isinstance(merged.get(key), dict):
            merged[key] = _merge(merged[key], value)
        else:
            merged[key] = copy.deepcopy(value)
    return merged


def _latency_control(raw) -> LatencyControlSpec | None:
    if raw is None:
        return None
    raw = _table(raw, "latency_control")
    _check_keys(raw, _LATENCY_CONTROL_KEYS, "latency_control.")
    pci = raw.get("pci")
    if not isinstance(pci, str) or not _BDF.match(pci):
        raise ConfigError(
            '`latency_control.pci` must be the CXL device\'s PCI address on this host, '
            f'such as "0000:a0:00.0"; got {pci!r}'
        )
    register = raw.get("register", DEFAULT_LATENCY_REGISTER)
    if not isinstance(register, str) or not _REGISTER.match(register):
        raise ConfigError(f'`latency_control.register` must look like "0xe08.l"; got {register!r}')
    return LatencyControlSpec(pci, register)


def _environment(index: int, raw, latency_control) -> Environment:
    where = f"environments[{index}]"
    raw = _table(raw, where)
    _check_keys(raw, _ENVIRONMENT_KEYS, f"{where}.")
    name = _check_name(raw.get("name"), f"{where}.name")
    memory = raw.get("memory")
    if memory is not None:
        _table(memory, f"{where}.memory")
    latency = raw.get("latency")
    if latency is not None:
        match = _HEX_VALUE.match(latency) if isinstance(latency, str) else None
        if not match:
            raise ConfigError(
                f'`{where}.latency` must be a quoted hex register value such as "ffff"; got {latency!r}'
            )
        if latency_control is None:
            raise ConfigError(
                f"`{where}.latency` needs a [latency_control] table naming the CXL device's PCI address"
            )
        latency = match.group(1).lower()
    return Environment(name, copy.deepcopy(memory), latency)


def _vary_items(vary, where: str) -> list[tuple[str, list]]:
    """Flatten a vary table (dotted or nested keys) into (key, values) pairs."""
    items = []

    def walk(table, prefix):
        for key, value in table.items():
            dotted = f"{prefix}{key}"
            if isinstance(value, dict):
                walk(value, dotted + ".")
            elif isinstance(value, list) and value:
                items.append((dotted, value))
            else:
                raise ConfigError(f"`{where}.vary.{dotted}` must be a non-empty list of values")

    walk(_table(vary, f"{where}.vary"), "")
    return items


def _label(value) -> str:
    if isinstance(value, bool):
        text = "true" if value else "false"
    elif isinstance(value, list):
        text = "+".join(_label(item) for item in value)
    elif isinstance(value, float):
        text = f"{value:g}"
    else:
        text = str(value)
    return re.sub(r"[^A-Za-z0-9._+=-]", "_", text)


# Settings declared by the work tag at the end of an experiment's name rather
# than by a "<key>-<value>" vary label.
_WORK_TAG_KEYS = ("workload.critical_ns", "workload.noncritical_ns", "workload.cs_lines",
                  "workload.lock_count", "workload.pin", "workload.cs_fence")


def _work_tag_from_data(data: dict) -> str:
    """config.work_tag() for raw (not yet validated) experiment data."""
    if data.get("bench", ExperimentConfig.bench) != "max":
        return ""
    workload = data.get("workload") if isinstance(data.get("workload"), dict) else {}
    sweep = data.get("sweep") if isinstance(data.get("sweep"), dict) else {}
    swept = {}
    var = str(sweep.get("var", "")).replace("-", "_")
    if var in ("critical_ns", "noncritical_ns"):
        values = sweep.get("values")
        if isinstance(values, list) and values:
            # as config.sweep_values(): a start or stop trims the list
            start, stop = sweep.get("start"), sweep.get("stop")
            kept = [v for v in values if (start is None or v >= start) and (stop is None or v <= stop)] or values
            swept[var] = (kept[0], kept[-1])
        else:
            swept[var] = (sweep.get("start"), sweep.get("stop"))
    tag = work_tag(workload.get("critical_ns"), workload.get("noncritical_ns"), workload.get("pin"),
                   swept=swept, cs_fence=workload.get("cs_fence"), cs_lines=workload.get("cs_lines"),
                   lock_count=workload.get("lock_count"))
    return re.sub(r"[^A-Za-z0-9._+=-]", "_", tag)


def _with_work_tag(name: str, data: dict, overrides) -> str:
    try:
        final = apply_overrides(copy.deepcopy(data), overrides)
    except ConfigError:
        return name  # reported when the run's config is built
    tag = _work_tag_from_data(final)
    return f"{name}-{tag}" if tag and not name.endswith(tag) else name


def _expand_experiment(index: int, raw, defaults: dict, base_dir: str, environment_names):
    """One [[experiments]] entry -> [(name, raw config data, sets memory, environments, sweep_max)].

    environments is the entry's `environments` filter, or None for all;
    sweep_max maps environment names to the largest sweep value to run there.
    """
    where = f"experiments[{index}]"
    entry = copy.deepcopy(_table(raw, where))
    file_ref = entry.pop("file", None)
    vary = entry.pop("vary", None)
    only_in = entry.pop("environments", None)
    sweep_max = entry.pop("sweep_max", None)
    if sweep_max is not None:
        _table(sweep_max, f"{where}.sweep_max")
        for env_name, limit in sweep_max.items():
            if env_name not in environment_names:
                raise ConfigError(
                    f"`{where}.sweep_max` names {env_name!r}, which is not an environment; "
                    f"choose from {', '.join(environment_names) or '(none defined)'}"
                )
            if isinstance(limit, bool) or not isinstance(limit, int) or limit < 1:
                raise ConfigError(f"`{where}.sweep_max.{env_name}` must be a whole number >= 1; got {limit!r}")
    if only_in is not None:
        if not environment_names:
            raise ConfigError(f"`{where}.environments` needs [[environments]] to choose from")
        if not isinstance(only_in, list) or not only_in or not all(isinstance(n, str) for n in only_in):
            raise ConfigError(f"`{where}.environments` must be a non-empty list of environment names")
        for env_name in only_in:
            if env_name not in environment_names:
                raise ConfigError(
                    f"`{where}.environments` names {env_name!r}, which is not an environment; "
                    f"choose from {', '.join(environment_names)}"
                )

    own, file_stem = {}, None
    if file_ref is not None:
        if not isinstance(file_ref, str):
            raise ConfigError(f"`{where}.file` must be a path to an experiment file")
        path = os.path.join(base_dir, file_ref)
        try:
            with open(path, "rb") as handle:
                own = tomllib.load(handle)
        except OSError as exc:
            raise ConfigError(f"`{where}.file`: cannot read {path}: {exc.strerror}") from None
        except tomllib.TOMLDecodeError as exc:
            raise ConfigError(f"`{where}.file`: {path} is not valid TOML: {exc}") from None
        file_stem = os.path.splitext(os.path.basename(file_ref))[0]
    own = _merge(own, entry)

    name = own.pop("name", None) or file_stem or own.get("bench") or defaults.get("bench") \
        or ExperimentConfig.bench
    _check_name(name, f"{where}.name")
    data = _merge(defaults, own)

    variations = _vary_items(vary, where) if vary is not None else []
    keys = [key for key, _ in variations]
    sets_memory = "memory" in own or any(k == "memory" or k.startswith("memory.") for k in keys)
    expanded = []
    for combination in itertools.product(*(values for _, values in variations)):
        run_data = copy.deepcopy(data)
        parts = [name]
        for key, value in zip(keys, combination):
            try:
                set_dotted(run_data, key, copy.deepcopy(value))
            except ConfigError as exc:
                raise ConfigError(f"`{where}.vary`: {exc}") from None
            if key not in _WORK_TAG_KEYS:
                parts.append(f"{key.rsplit('.', 1)[-1]}-{_label(value)}")
        expanded.append(("-".join(parts), run_data, sets_memory, only_in, sweep_max))
    return expanded


def suite_from_data(data: dict, overrides=(), *, base_dir: str = ".", default_name: str = "suite",
                    source_text: str = "") -> Suite:
    experiment_keys = {f.name for f in fields(ExperimentConfig)}
    for key in data:
        if key not in _SUITE_KEYS and key in experiment_keys:
            raise ConfigError(
                f"`{key}` is an experiment setting; put it under [defaults] or in an [[experiments]] entry"
            )
    _check_keys(data, _SUITE_KEYS, "")
    name = _check_name(data.get("name", default_name), "name")
    cgroup = data.get("cgroup")
    if cgroup is not None and (not isinstance(cgroup, str) or not os.path.isabs(cgroup)):
        raise ConfigError(f"`cgroup` must be the absolute path of a cgroup.procs file; got {cgroup!r}")
    defaults = copy.deepcopy(_table(data.get("defaults", {}), "defaults"))
    if "name" in defaults:
        raise ConfigError("`defaults.name` is not allowed; each experiment is named separately")
    latency_control = _latency_control(data.get("latency_control"))

    raw_environments = data.get("environments", [])
    if not isinstance(raw_environments, list):
        raise ConfigError("`environments` must be an array of tables ([[environments]])")
    environments = [_environment(i, raw, latency_control) for i, raw in enumerate(raw_environments)]
    _check_unique([env.name for env in environments], "environment")
    if "memory" in defaults and any(env.memory is not None for env in environments):
        raise ConfigError("`defaults.memory` conflicts with environments that set `memory`; set it in one place")

    raw_experiments = data.get("experiments")
    if not isinstance(raw_experiments, list) or not raw_experiments:
        raise ConfigError("a suite needs at least one [[experiments]] entry")
    environment_names = [env.name for env in environments]
    experiments = []
    for index, raw in enumerate(raw_experiments):
        experiments.extend(_expand_experiment(index, raw, defaults, base_dir, environment_names))
    experiments = [
        (_with_work_tag(exp_name, exp_data, overrides), exp_data, sets_memory, only_in, sweep_max)
        for exp_name, exp_data, sets_memory, only_in, sweep_max in experiments
    ]
    _check_unique([exp_name for exp_name, _, _, _, _ in experiments], "experiment")

    runs = []
    for env in environments or [None]:
        for exp_name, exp_data, sets_memory, only_in, sweep_max in experiments:
            if only_in is not None and env.name not in only_in:
                continue
            key = f"{env.name}/{exp_name}" if env else exp_name
            run_data = copy.deepcopy(exp_data)
            limit = (sweep_max or {}).get(env.name) if env else None
            if limit is not None:
                sweep = run_data.get("sweep")
                if isinstance(sweep, dict) and "values" in sweep and not isinstance(sweep.get("stop"), int):
                    sweep["stop"] = limit  # trims the explicit values
                elif not isinstance(sweep, dict) or not isinstance(sweep.get("stop"), int):
                    raise ConfigError(f"run {key}: `sweep_max` needs the experiment to have a sweep with a `stop`")
                else:
                    sweep["stop"] = min(sweep["stop"], limit)
            if env is not None and env.memory is not None:
                if sets_memory:
                    raise ConfigError(
                        f"experiment {exp_name!r} sets `memory`, which environment {env.name!r} "
                        "also sets; set it in one place"
                    )
                run_data["memory"] = copy.deepcopy(env.memory)
            run_data["name"] = f"{env.name}-{exp_name}" if env else exp_name
            try:
                cfg = config_from_data(run_data, overrides)
                check_new_run(cfg)
            except ConfigError as exc:
                raise ConfigError(f"run {key}: {exc}") from None
            runs.append(PlannedRun(key, exp_name, env.name if env else None, cfg))
    return Suite(name, runs, environments, latency_control, list(overrides), source_text, cgroup)


def load_suite(path: str, overrides=()) -> Suite:
    """Load and expand a suite file; every run's config is validated up front."""
    try:
        with open(path, "rb") as handle:
            text = handle.read().decode("utf-8")
    except OSError as exc:
        raise ConfigError(f"cannot read suite {path}: {exc.strerror}") from None
    try:
        data = tomllib.loads(text)
        return suite_from_data(
            data, overrides,
            base_dir=os.path.dirname(os.path.abspath(path)),
            default_name=os.path.splitext(os.path.basename(path))[0],
            source_text=text,
        )
    except tomllib.TOMLDecodeError as exc:
        raise ConfigError(f"{path}: invalid TOML: {exc}") from None
    except ConfigError as exc:
        raise ConfigError(f"{path}: {exc}") from None


def run_matches(patterns, key: str, experiment: str, environment: str | None) -> bool:
    """--only: a run matches a glob on its key, experiment or environment name."""
    return any(
        fnmatch.fnmatchcase(name, pattern)
        for pattern in patterns
        for name in (key, experiment, environment or "")
    )


def run_folder(suite_dir: str, run: PlannedRun) -> str:
    return os.path.join(suite_dir, *run.key.split("/"))


def suite_from_record(suite_dir: str) -> Suite:
    """Rebuild a suite from its folder: suite.json plus each run's config.toml.

    Resuming never re-reads the original suite file, so editing or moving it
    (or the experiment files it names) cannot change a suite in progress.
    """
    record = read_json(os.path.join(suite_dir, SUITE_RECORD))
    if record is None:
        raise ConfigError(f"{suite_dir} has no readable {SUITE_RECORD}; it is not a suite folder")
    control = record.get("latency_control")
    environments = [
        Environment(env["name"], env.get("memory"), env.get("latency"))
        for env in record.get("environments", [])
    ]
    runs = []
    for entry in record.get("runs", []):
        run = PlannedRun(entry["key"], entry["experiment"], entry.get("environment"), None)
        run.cfg = load_config(os.path.join(run_folder(suite_dir, run), CONFIG_FILE))
        runs.append(run)
    return Suite(
        record["name"], runs, environments,
        LatencyControlSpec(control["pci"], control["register"]) if control else None,
        record.get("overrides", []),
        cgroup=record.get("cgroup"),
    )


# --------------------------------------------------------------------------
# Describing a plan (--list).
# --------------------------------------------------------------------------

@dataclass
class BuildPlan:
    dir: str
    hardware_cxl: bool
    mutex_names: list[str] = field(default_factory=list)
    tigon: bool = False


def plan_builds(runs) -> list[BuildPlan]:
    """One build per build folder, covering every lock and app its runs need."""
    plans: dict[str, BuildPlan] = {}
    for run in runs:
        plan = plans.setdefault(run.build_dir, BuildPlan(run.build_dir, run.cfg.memory.placement == "locks"))
        for lock in resolve_lock_names(run.cfg.locks):
            if lock not in plan.mutex_names:
                plan.mutex_names.append(lock)
        plan.tigon = plan.tigon or run.cfg.is_tigon
    return list(plans.values())


def executions(cfg: ExperimentConfig) -> int:
    points = len(sweep_values(cfg.sweep)) if cfg.sweep else 1
    return len(resolve_lock_names(cfg.locks)) * points * cfg.repetitions


def seconds_per_execution(cfg: ExperimentConfig) -> float:
    if cfg.is_tigon:
        return max(1, int(cfg.seconds)) + tigon_warmup_seconds(cfg.seconds, cfg.tigon.warmup_seconds)
    return cfg.seconds + (with_run_defaults(cfg).workload.warmup or 0)


def format_duration(seconds: float) -> str:
    seconds = int(round(seconds))
    hours, rest = divmod(seconds, 3600)
    minutes, seconds = divmod(rest, 60)
    return f"{hours}h {minutes:02d}m {seconds:02d}s" if hours else f"{minutes}m {seconds:02d}s"


def _placement_text(cfg: ExperimentConfig) -> str:
    if cfg.memory.placement == "none":
        return "none"
    if cfg.memory.placement == "interleave":
        return f"interleave nodes {','.join(map(str, cfg.memory.nodes))}"
    return f"{cfg.memory.placement} node {cfg.memory.node}"


def _environment_text(suite: Suite, env: Environment) -> str:
    parts = []
    if env.memory is not None:
        parts.append(", ".join(f"memory.{key} = {value}" for key, value in env.memory.items()))
    control = suite.latency_control
    if env.latency is not None:
        parts.append(f"CXL latency {control.register}={env.latency} on {control.pci}")
    elif control is not None:
        parts.append("CXL latency at the host's setting")
    return "; ".join(parts) or "as configured"


def describe_suite(suite: Suite, statuses: dict[str, str] | None = None) -> str:
    lines = [f"Suite {suite.name}: {len(suite.runs)} runs"]
    experiments = len({run.experiment for run in suite.runs})
    if suite.environments and len(suite.runs) == len(suite.environments) * experiments:
        lines[0] += f" ({len(suite.environments)} environments x {experiments} experiments)"
    if suite.cgroup:
        lines.append(f"Runs in the cgroup of {suite.cgroup}")
    if suite.environments:
        lines += ["", "Environments:"]
        width = max(len(env.name) for env in suite.environments)
        lines += [f"  {env.name:<{width}}  {_environment_text(suite, env)}" for env in suite.environments]

    width = max(len(run.key) for run in suite.runs)
    header = f"  {'run':<{width}}  {'bench':<10}  {'placement':<15}  {'locks':>5}  {'points':>6}  {'reps':>4}  {'execs':>6}  {'time':>12}"
    if statuses is not None:
        header += "  status"
    lines += ["", "Runs:", header]
    total_executions, total_seconds = 0, 0.0
    for run in suite.runs:
        cfg = run.cfg
        count = executions(cfg)
        seconds = count * seconds_per_execution(cfg)
        total_executions += count
        total_seconds += seconds
        points = len(sweep_values(cfg.sweep)) if cfg.sweep else 1
        line = (
            f"  {run.key:<{width}}  {cfg.bench:<10}  {_placement_text(cfg):<15}  "
            f"{len(resolve_lock_names(cfg.locks)):>5}  {points:>6}  {cfg.repetitions:>4}  "
            f"{count:>6}  {format_duration(seconds):>12}"
        )
        if statuses is not None:
            line += f"  {statuses.get(run.key, 'pending')}"
        lines.append(line)

    lines += ["", "Builds:"]
    for plan in plan_builds(suite.runs):
        args = " ".join(required_cpp_args(plan.hardware_cxl, plan.mutex_names))
        lines.append(f"  {plan.dir + '/':<20}  {args}{'  + Tigon' if plan.tigon else ''}")
    if suite.overrides:
        lines += ["", "Overrides: " + " ".join(f"-o {override}" for override in suite.overrides)]
    lines += [
        "",
        f"Total: {total_executions} benchmark executions, about {format_duration(total_seconds)} of benchmark "
        "time (measured plus warmup; excludes builds, startup and plotting).",
    ]
    return "\n".join(lines)


# --------------------------------------------------------------------------
# Host state: the CXL latency register.
# --------------------------------------------------------------------------

def _run_setpci(command: list[str]) -> str:
    if os.geteuid() != 0:
        command = ["sudo", *command]
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, check=False)
    if result.returncode != 0:
        raise RuntimeError(f"`{' '.join(command)}` failed: {result.stderr.strip() or result.returncode}")
    return result.stdout


def write_cgroup(path: str, pid: str):
    """Move a process into a cgroup by writing its PID to cgroup.procs (via sudo)."""
    if os.geteuid() == 0:
        with open(path, "w", encoding="utf-8") as handle:
            handle.write(pid + "\n")
        return
    result = subprocess.run(["sudo", "tee", path], input=pid + "\n", stdout=subprocess.DEVNULL,
                            stderr=subprocess.PIPE, text=True, check=False)
    if result.returncode != 0:
        raise RuntimeError(f"could not join the cgroup of {path}: {result.stderr.strip()}")


class LatencyControl:
    """Reads, sets and restores the CXL latency register with setpci.

    The original value is saved before the first change and written back
    when the suite ends, however it ends (including Ctrl-C and SIGTERM).
    """

    def __init__(self, spec: LatencyControlSpec, run_command=None):
        self.spec = spec
        self._run = run_command or _run_setpci
        self.original: str | None = None
        self.current: str | None = None

    @staticmethod
    def check_available():
        if not sys.platform.startswith("linux"):
            raise ConfigError("CXL latency control requires Linux")
        if shutil.which("setpci") is None:
            raise ConfigError("CXL latency control requires setpci (pciutils) on PATH")

    def _read(self) -> str:
        value = self._run(["setpci", "-s", self.spec.pci, self.spec.register]).strip()
        match = _HEX_VALUE.match(value)
        if not match:
            raise RuntimeError(f"could not read the CXL latency register: setpci printed {value!r}")
        return match.group(1).lower()

    def save_original(self) -> str:
        self.original = self.current = self._read()
        return self.original

    def apply(self, value: str):
        # Compare numerically: setpci prints .l registers zero-padded to 8 digits.
        if self.current is not None and int(value, 16) == int(self.current, 16):
            return
        self._run(["setpci", "-s", self.spec.pci, f"{self.spec.register}={value}"])
        self.current = None  # unknown until the readback succeeds
        actual = self._read()
        if int(actual, 16) != int(value, 16):
            raise RuntimeError(f"CXL latency readback mismatch: wrote {value}, read {actual}")
        self.current = value

    def restore(self):
        if self.original is not None:
            self.apply(self.original)

    def restore_command(self) -> str:
        return f"sudo setpci -s {self.spec.pci} {self.spec.register}={self.original}"


# --------------------------------------------------------------------------
# Running a suite.
# --------------------------------------------------------------------------

class SuiteTerminated(KeyboardInterrupt):
    """SIGTERM, handled like Ctrl-C so host state is restored; stops the suite."""


class SuiteStopped(KeyboardInterrupt):
    """Ctrl-C pressed again soon after interrupting a run; stops the suite.

    A plain KeyboardInterrupt while a run is going interrupts only that run.
    """


def _raise_terminated(signum, frame):
    raise SuiteTerminated()


def run_child(command: list[str], env: dict) -> int:
    """Run one experiment process; on interruption, let it record itself first."""
    process = subprocess.Popen(command, env=env)
    try:
        return process.wait()
    except KeyboardInterrupt as exc:
        if isinstance(exc, SuiteTerminated):
            process.send_signal(signal.SIGINT)  # Ctrl-C already reached the child
        try:
            process.wait(timeout=_CHILD_EXIT_GRACE_SECONDS)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        except KeyboardInterrupt:  # pressed again while the run records itself
            process.kill()
            process.wait()
            raise SuiteStopped() from None
        raise


@dataclass
class SuiteOptions:
    only: list[str] = field(default_factory=list)
    no_build: bool = False
    stop_on_failure: bool = False


class SuiteRunner:
    def __init__(self, suite: Suite, suite_dir: str, options: SuiteOptions | None = None, *,
                 child=run_child, setpci=None, cgroup_writer=None, out=None, sleep=time.sleep):
        self.suite = suite
        self._cgroup_writer = cgroup_writer or write_cgroup
        self.suite_dir = suite_dir
        self.options = options or SuiteOptions()
        self._child = child
        self._setpci = setpci
        self._out = out or sys.stdout
        self._sleep = sleep
        self.record_path = os.path.join(suite_dir, SUITE_RECORD)
        self.log_path = os.path.join(suite_dir, SUITE_LOG)
        self.record: dict = read_json(self.record_path) or {}

    def _print(self, message: str = ""):
        """Print, and append to suite.log so the record outlives the terminal."""
        print(message, file=self._out, flush=True)
        stamp = utc_now()
        try:
            with open(self.log_path, "a", encoding="utf-8") as log:
                for line in message.splitlines() or [""]:
                    log.write(f"{stamp} {line}\n" if line.strip() else "\n")
        except OSError:
            pass  # the log is a convenience; never let it stop the suite

    def _warn(self, message: str):
        self._print(f"==> WARNING: {message}")

    def _write(self):
        write_json_atomic(self.record_path, self.record)

    def _entry(self, run: PlannedRun) -> dict:
        return next(entry for entry in self.record["runs"] if entry["key"] == run.key)

    def status(self, run: PlannedRun) -> str:
        record = read_record(run_folder(self.suite_dir, run))
        return record.get("status", "unknown") if record else "pending"

    # -- setup ---------------------------------------------------------------

    def create(self, source: str | None = None):
        """Make a new suite folder with a prepared run folder per run."""
        if os.path.exists(self.record_path):
            raise ConfigError(f"{self.suite_dir} already holds a suite; resume it with --resume")
        os.makedirs(self.suite_dir, exist_ok=True)
        with open(os.path.join(self.suite_dir, SUITE_FILE), "w", encoding="utf-8") as handle:
            handle.write(self.suite.source_text)
        for run in self.suite.runs:
            self._prepare_run_folder(run)
        control = self.suite.latency_control
        self.record = {
            "name": self.suite.name,
            "status": "planned",
            "created_utc": utc_now(),
            "source": source,
            "overrides": self.suite.overrides,
            "cgroup": self.suite.cgroup,
            "latency_control": {"pci": control.pci, "register": control.register} if control else None,
            "environments": [
                {"name": env.name, "memory": env.memory, "latency": env.latency}
                for env in self.suite.environments
            ],
            "runs": [
                {"key": run.key, "experiment": run.experiment, "environment": run.environment,
                 "status": "pending"}
                for run in self.suite.runs
            ],
            "sessions": [],
            "git": git_info(),
            "host": host_info(),
        }
        self._write()

    def _prepare_run_folder(self, run: PlannedRun):
        folder = run_folder(self.suite_dir, run)
        os.makedirs(folder, exist_ok=True)
        with open(os.path.join(folder, CONFIG_FILE), "w", encoding="utf-8") as handle:
            handle.write(to_toml(run.cfg))

    def selected_runs(self) -> list[PlannedRun]:
        patterns = self.options.only
        if not patterns:
            return list(self.suite.runs)
        chosen = [
            run for run in self.suite.runs
            if run_matches(patterns, run.key, run.experiment, run.environment)
        ]
        if not chosen:
            examples = ", ".join(run.key for run in self.suite.runs[:3])
            raise ConfigError(f"no runs match --only {' '.join(patterns)}; runs are named like {examples}")
        return chosen

    def _check_host(self, pending: list[PlannedRun]):
        if self.suite.cgroup and not os.path.exists(self.suite.cgroup):
            raise ConfigError(
                f"cgroup file {self.suite.cgroup} does not exist; create the cgroup "
                "or remove `cgroup` from the suite"
            )
        checked = set()
        for run in pending:
            placement = (run.cfg.memory.placement, run.cfg.memory.node, tuple(run.cfg.memory.nodes or ()))
            if placement not in checked:
                check_host(run.cfg)
                checked.add(placement)
        if self._needs_latency(pending) and self._setpci is None:
            LatencyControl.check_available()

    def _needs_latency(self, runs) -> bool:
        return any(
            (env := self.suite.environment(run.environment)) is not None and env.latency is not None
            for run in runs
        )

    # -- the run loop ----------------------------------------------------------

    def run(self) -> int:
        """Run every selected run that is not complete. Returns an exit code."""
        selected = self.selected_runs()
        pending = [run for run in selected if self.status(run) != "complete"]
        done = len(selected) - len(pending)
        self._print(f"Suite {self.suite.name}: {len(pending)} of {len(selected)} selected runs to do"
                    + (f" ({done} already complete)" if done else "") + f"  [{self.suite_dir}]")
        if not pending:
            return 0
        self._check_host(pending)

        session = {"command": command_line(), "started_utc": utc_now(), "only": self.options.only}
        self.record.setdefault("sessions", []).append(session)
        self.record["status"] = "running"
        self._write()

        latency = None
        status = "failed"
        previous_handler = signal.signal(signal.SIGTERM, _raise_terminated)
        try:
            if self.suite.cgroup:
                self._join_cgroup(self.suite.cgroup)
                session["cgroup_joined"] = self.suite.cgroup
                self._print(f"==> Joined the cgroup of {self.suite.cgroup}; builds and runs inherit it")
            if self._needs_latency(pending):
                latency = LatencyControl(self.suite.latency_control, self._setpci)
                session["latency_original"] = latency.save_original()
                self._write()
                self._print(f"==> Saved CXL latency {latency.spec.register}={latency.original}; "
                            f"if this process is killed, restore it with: {latency.restore_command()}")
            self._build(pending, session)
            self._run_pending(pending, latency)
            status = "complete" if all(self.status(run) == "complete" for run in self.suite.runs) \
                else "incomplete"
        except KeyboardInterrupt as exc:
            status = "interrupted"
            how = "SIGTERM" if isinstance(exc, SuiteTerminated) else "Ctrl-C"
            self._warn(f"suite stopped ({how}); unfinished runs rerun with --resume")
            raise
        except BaseException as exc:
            session["error"] = f"{type(exc).__name__}: {exc}"
            raise
        finally:
            signal.signal(signal.SIGTERM, previous_handler)
            if latency is not None:
                self._restore_latency(latency, session)
            session["finished_utc"] = utc_now()
            session["status"] = status
            self.record["status"] = status
            self._write()
            self._print_summary(selected)
        failed = [run for run in selected if self.status(run) != "complete"]
        return 1 if failed else 0

    def _join_cgroup(self, path: str):
        self._cgroup_writer(path, str(os.getpid()))

    def _build(self, pending: list[PlannedRun], session: dict):
        session["builds"] = []
        for plan in plan_builds(pending):
            if self.options.no_build:
                self._print(f"==> Reusing {plan.dir}/ (--no-build); each run checks that it fits")
                session["builds"].append({"dir": plan.dir, "skipped": True})
                continue
            self._print(f"==> Building {plan.dir}/")
            build(plan.dir, hardware_cxl=plan.hardware_cxl, mutex_names=plan.mutex_names, tigon=plan.tigon)
            session["builds"].append({"dir": plan.dir, "cpp_args": configured_cpp_args(plan.dir), "skipped": False})
            self._write()

    def _run_pending(self, pending: list[PlannedRun], latency: LatencyControl | None):
        total = len(pending)
        index = 0
        for env_name, group in itertools.groupby(pending, key=lambda run: run.environment):
            group = list(group)
            env = self.suite.environment(env_name)
            problem = self._enter_environment(env, latency)
            if problem is not None:
                # Running at the wrong latency would mislabel the data; skip instead.
                for run in group:
                    self._skip(run, problem)
                index += len(group)
                self._warn(f"skipped the {len(group)} run(s) of environment {env.name}: {problem}"
                           + self._continuing(total - index))
                if self.options.stop_on_failure:
                    self._print("==> Stopping at the first failure (--stop-on-failure)")
                    return
                continue
            for run in group:
                index += 1
                interrupted = self._run_one(run, env, latency, index, total)
                remaining = total - index
                ok = self._entry(run)["status"] == "complete"
                self._report(run, remaining if ok or not self.options.stop_on_failure else 0)
                if not ok and self.options.stop_on_failure:
                    self._print("==> Stopping at the first failure (--stop-on-failure)")
                    return
                if interrupted and remaining:
                    self._pause_after_interrupt()

    def _enter_environment(self, env: Environment | None, latency) -> str | None:
        """Set the environment's CXL latency; on failure, the reason to skip its runs."""
        if latency is None or env is None:
            return None
        target = env.latency if env.latency is not None else f"the host's setting ({latency.original})"
        try:
            if env.latency is not None:
                latency.apply(env.latency)
                self._print(f"==> Environment {env.name}: CXL latency set to {env.latency}")
            else:
                latency.restore()
                self._print(f"==> Environment {env.name}: CXL latency at the host's setting ({latency.original})")
        except Exception as exc:  # sudo timed out, setpci failed, readback mismatch, ...
            return f"could not set the CXL latency to {target}: {exc}"
        return None

    def _skip(self, run: PlannedRun, reason: str):
        entry = self._entry(run)
        entry["status"] = "skipped"
        entry["error"] = reason
        entry.pop("data_points", None)
        self._write()

    def _pause_after_interrupt(self):
        self._print(f"==> Continuing with the next run in {_INTERRUPT_PAUSE_SECONDS} s; "
                    "press Ctrl-C again to stop the suite")
        try:
            self._sleep(_INTERRUPT_PAUSE_SECONDS)
        except KeyboardInterrupt as exc:
            if isinstance(exc, (SuiteTerminated, SuiteStopped)):
                raise
            raise SuiteStopped() from None

    @staticmethod
    def _continuing(remaining: int) -> str:
        return f"; continuing with the remaining {remaining} run(s)" if remaining else ""

    def _report(self, run: PlannedRun, remaining: int):
        """One line per finished run; a WARNING for anything short of complete."""
        entry = self._entry(run)
        status = entry["status"]
        points = entry.get("data_points") or {}
        counts = f"{points['written']}/{points['expected']} points" if points else "no data points"
        if status == "complete":
            missing = points.get("expected", 0) - points.get("written", 0)
            if missing:
                self._warn(f"{run.key} completed with {missing} of {points['expected']} data points "
                           "missing (benchmark executions that failed or hung; see its logs/)")
            else:
                self._print(f"==> {run.key}: complete ({counts})")
            return
        reason = (entry.get("error") or "").strip().splitlines()
        detail = f": {reason[0][:200]}" if reason else ""
        self._warn(f"{run.key} {status} ({counts}){detail}" + self._continuing(remaining))

    def _run_one(self, run: PlannedRun, env: Environment | None, latency, index: int, total: int) -> bool:
        """Run one experiment and record how it ended.

        Returns True when Ctrl-C interrupted it. Anything that goes wrong
        with this run, short of stopping the suite, is recorded on its entry
        instead of raised.
        """
        folder = run_folder(self.suite_dir, run)
        entry = self._entry(run)
        code, interrupted, error = None, False, None
        try:
            if read_record(folder) is not None:  # an earlier attempt that did not complete
                attempt = self._move_aside(folder)
                entry.setdefault("attempts", []).append(os.path.relpath(attempt, self.suite_dir))
                self._prepare_run_folder(run)
                self._print(f"==> Earlier attempt of {run.key} moved to {attempt}")
            entry["status"] = "running"
            self._write()

            self._print(f"\n==> [{index}/{total}] {run.key}")
            command = [
                sys.executable, "-m", "scripts", "run", os.path.join(folder, CONFIG_FILE),
                "--dir", folder, "--build-dir", run.build_dir, "--no-build",
            ]
            context = {"name": self.suite.name, "dir": self.suite_dir, "run": run.key,
                       "cgroup": self.suite.cgroup,
                       "environment": self._environment_context(env, latency)}
            child_env = {**os.environ, SUITE_CONTEXT_ENV: json.dumps(context)}
            code = self._child(command, child_env)
        except (SuiteTerminated, SuiteStopped):
            self._record_result(entry, folder, None, interrupted=True)
            raise
        except KeyboardInterrupt:  # Ctrl-C: this run stops, the suite goes on
            interrupted = True
        except Exception as exc:
            error = f"the suite could not run it: {type(exc).__name__}: {exc}"
        self._record_result(entry, folder, code, interrupted=interrupted, error=error)
        return interrupted

    def _record_result(self, entry: dict, folder: str, code: int | None, *,
                       interrupted: bool = False, error: str | None = None):
        result = read_record(folder)
        entry["exit_code"] = code
        entry.pop("data_points", None)
        if error is not None:
            entry["status"] = "failed"
            entry["error"] = error
        elif result is None:
            entry["status"] = "interrupted" if interrupted else "failed"
            entry["error"] = ("interrupted before the run recorded itself" if interrupted
                              else "the run exited before recording itself; see the output above")
        else:
            status = result.get("status")
            entry["data_points"] = result.get("data_points")
            if result.get("error"):
                entry["error"] = result["error"]
            else:
                entry.pop("error", None)
            if status == "running":  # killed before it could record how it ended
                if interrupted or code is None:
                    status = "interrupted"
                else:
                    status = "failed"
                    entry["error"] = (f"the run process ended ({_format_return_code(code)}) "
                                      "without recording how")
                    if code == -signal.SIGKILL:
                        entry["error"] += "; a SIGKILL often means the OOM killer"
            elif status == "interrupted" and not interrupted:
                entry["error"] = entry.get("error") or "the run process was interrupted by a signal"
            entry["status"] = status
        self._write()

    def _environment_context(self, env: Environment | None, latency) -> dict | None:
        if env is None:
            return None
        context = {"name": env.name, "memory": env.memory}
        control = self.suite.latency_control
        if control is not None:
            if env.latency is not None:
                context["cxl_latency"] = {"pci": control.pci, "register": control.register, "value": env.latency}
            else:
                original = latency.original if latency is not None else None
                context["cxl_latency"] = {"pci": control.pci, "register": control.register,
                                          "value": original, "host_setting": True}
        return context

    @staticmethod
    def _move_aside(folder: str) -> str:
        attempt = 1
        while os.path.exists(f"{folder}.attempt-{attempt}"):
            attempt += 1
        target = f"{folder}.attempt-{attempt}"
        os.rename(folder, target)
        return target

    def _restore_latency(self, latency: LatencyControl, session: dict):
        try:
            latency.restore()
            self._print(f"==> Restored CXL latency {latency.spec.register}={latency.original}")
        except Exception as exc:  # never mask the suite's own outcome
            session["latency_restore_error"] = str(exc)
            self._print(f"ERROR: could not restore the CXL latency ({exc}); run: {latency.restore_command()}")

    def _print_summary(self, selected: list[PlannedRun]):
        self._print(f"\nSuite {self.suite.name} [{self.suite_dir}]")
        width = max(len(run.key) for run in selected)
        for run in selected:
            entry = self._entry(run)
            status = entry.get("status", "pending")
            points = entry.get("data_points") or {}
            detail = f"{points['written']}/{points['expected']} points" if points else ""
            if status != "complete" and entry.get("error"):
                detail = (detail + "  " if detail else "") + entry["error"].splitlines()[0][:100]
            self._print(f"  {run.key:<{width}}  {status:<11}  {detail}")


def new_suite_dir(name: str, root: str = SUITES_ROOT) -> str:
    return os.path.join(root, f"{timestamp()}-{name}")
