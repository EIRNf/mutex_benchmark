"""RunSettings: everything one run needs, resolved from its config and paths.

The builder, runner, data loader, plotter and run record all take a
RunSettings argument instead of reading shared global state, so several runs
can be prepared, inspected or loaded in one process (scripts/compare.py loads
every run of a suite this way). It is immutable; use dataclasses.replace() to
derive a variant.

Field names follow the attributes the pipeline historically read from the
global Constants object, so each `Constants.x` became `run.x`.
"""

from __future__ import annotations

import logging
import os
from dataclasses import dataclass

from . import shim
from .builder import default_build_dir
from .config import (
    ConfigError,
    ExperimentConfig,
    RunPaths,
    resolve_lock_names,
    run_work_tag,
    sweep_values,
    tigon_warmup_seconds,
    with_run_defaults,
)
from .constants import Constants

Defaults = Constants.Defaults


@dataclass(frozen=True)
class RunSettings:
    cfg: ExperimentConfig
    experiment_name: str
    mutex_names: list[str]
    # Tigon: locks the selection named that cannot be injected at the run's
    # sites, each with the reason (shim.tigon_unusable); left out of mutex_names.
    refused_locks: dict[str, str]
    bench: str
    executable: str                 # relative to build_dir
    bench_n_threads: int
    bench_n_seconds: float
    n_program_iterations: int

    capture: str                    # latency | throughput | rusage
    rusage: bool
    thread_level: bool
    iter: bool                      # has a sweep
    iter_variable_name: str | None  # the swept variable, None without a sweep
    iter_range: list[int] | None    # [start, stop + 1, step]; [first, last + 1, 0] for explicit values
    iter_values: list[int] | None   # every value the sweep runs, in order

    data_folder: str
    figs_folder: str
    logs_folder: str
    run_dir: str | None             # holds config.toml and run.json
    skip_experiment: bool           # plot existing data instead of running

    groups: int | None
    critical_delay: int             # legacy, latency only; -1 = not set
    noncritical_delay: int          # legacy, latency only; -1 = not set
    critical_ns: int                # added work; 0 = none
    noncritical_ns: int             # added work (mean); 0 = none
    cs_lines: int                   # shared lines the critical section writes; 0 = none
    lock_count: int                 # locks a run picks from at random; 1 = the one lock
    warmup_seconds: float | None    # None = not recorded (a run from before warmup existed)
    pin: str                        # none | compact | scatter
    cs_fence: bool | None           # benchmark fences the critical section; None = old run (it did)
    work_tag: str                   # data file fragment declaring added work and pinning
    stagger_ms: int
    low_contention: bool

    tigon_query: str
    tigon_protocol: str
    tigon_partitions: int | None
    tigon_partition_ratio: str | None
    tigon_warmup_seconds: int | None
    tigon_read_write_ratio: int
    tigon_read_only_ratio: int
    tigon_cross_ratio: int
    tigon_cross_partitions: int
    tigon_keys: int
    tigon_zipf: float
    tigon_neworder_dist: int
    tigon_payment_dist: int
    tigon_sites: list[str] | None     # None: a run recorded before the sites existed (latch)
    tigon_shim_fence: str | None      # auto | on | off; None: before the setting (always on)
    bench_variant: str              # Tigon workload fragment of file names, "" otherwise

    plot: str
    skip_plotting: bool
    faceted: bool | None            # None = choose by series count
    show: bool
    scatter: bool
    max_n_points: int
    variability: bool
    speedup: bool
    speedup_ref: str | None
    heatmap_ref: str | None
    no_heatmap: bool
    stdev_scale: float
    averages: bool
    log_scale: bool

    placement: str                  # none | process | locks | interleave
    hardware_cxl: bool              # placement == "locks": -Dhardware_cxl build
    numa_node: int | None
    numa_nodes: tuple[int, ...] | None   # interleave: the nodes the pages alternate over
    build_dir: str
    skip_build: bool                # reuse build_dir as is (still verified)

    log: int                        # console log level


def _iter_range(sweep) -> list[int]:
    """[start, stop + 1, step]; for explicit values, [first, last + 1, 0]."""
    if sweep.values is not None:
        values = sweep_values(sweep)
        return [values[0], values[-1] + 1, 0]
    return [sweep.start, sweep.stop + 1, sweep.step]


def resolve_run(cfg: ExperimentConfig, paths: RunPaths | None = None, *,
                build_dir: str | None = None, skip_build: bool | None = None) -> RunSettings:
    """Resolve a validated config, its output paths and build choice for one run.

    build_dir defaults to the placement's own build folder (build/ or
    build-hardware_cxl/). skip_build defaults to MUTEX_BENCH_SKIP_BUILD=1.
    A new run (paths not reusing data) gets with_run_defaults(), so its
    config.toml records the warmup and pinning it ran with.
    """
    if paths is None:
        paths = RunPaths.legacy(Defaults.DATA_FOLDER, Defaults.LOGS_FOLDER, False)
    if not paths.reuse:
        cfg = with_run_defaults(cfg)
    if skip_build is None:
        skip_build = os.environ.get("MUTEX_BENCH_SKIP_BUILD") == "1"
    hardware_cxl = cfg.memory.placement == "locks"
    w, t, p = cfg.workload, cfg.tigon, cfg.plot
    is_tpcc = cfg.bench == "tigon_tpcc"
    stagger_ms = w.stagger_ms if w.stagger_ms is not None else 0

    tigon = dict(
        tigon_query=t.query or ("mixed" if is_tpcc else "rmw"),
        tigon_protocol=t.protocol or "TwoPL",
        tigon_partitions=t.partitions,
        tigon_partition_ratio=t.partition_ratio,
        tigon_warmup_seconds=t.warmup_seconds,
        tigon_read_write_ratio=t.read_write_ratio if t.read_write_ratio is not None else 80,
        tigon_read_only_ratio=t.read_only_ratio if t.read_only_ratio is not None else 0,
        tigon_cross_ratio=t.cross_ratio if t.cross_ratio is not None else 0,
        tigon_cross_partitions=t.cross_partitions if t.cross_partitions is not None else 2,
        tigon_keys=t.keys if t.keys is not None else 200000,
        tigon_zipf=t.zipf if t.zipf is not None else 0.0,
        tigon_neworder_dist=t.neworder_dist if t.neworder_dist is not None else 10,
        tigon_payment_dist=t.payment_dist if t.payment_dist is not None else 15,
        tigon_sites=list(t.sites) if t.sites is not None else None,
        tigon_shim_fence=t.shim_fence,
    )

    mutex_names = resolve_lock_names(cfg.locks)
    refused = {}
    if cfg.is_tigon and t.sites is not None:
        # Recorded runs from before the sites keep their lock list, so they re-plot.
        for name in mutex_names:
            reason = shim.tigon_unusable(name, t.sites)
            if reason is not None:
                refused[name] = reason
        mutex_names = [name for name in mutex_names if name not in refused]
        if not mutex_names:
            raise ConfigError("no lock in the selection can be injected into Tigon: "
                              + "; ".join(f"{name}: {why}" for name, why in refused.items()))

    return RunSettings(
        cfg=cfg,
        experiment_name=cfg.name,
        mutex_names=mutex_names,
        refused_locks=refused,
        bench=cfg.bench,
        executable=Defaults.BENCH_EXECUTABLES[cfg.bench],
        bench_n_threads=cfg.threads,
        bench_n_seconds=cfg.seconds,
        n_program_iterations=cfg.repetitions,
        capture=cfg.capture,
        rusage=cfg.capture == "rusage",
        thread_level=cfg.capture in ("throughput", "rusage"),
        iter=cfg.sweep is not None,
        iter_variable_name=cfg.sweep.var if cfg.sweep else None,
        iter_range=_iter_range(cfg.sweep) if cfg.sweep else None,
        iter_values=sweep_values(cfg.sweep) if cfg.sweep else None,
        data_folder=paths.data,
        figs_folder=paths.plots,
        logs_folder=paths.logs,
        run_dir=paths.run_dir,
        skip_experiment=paths.reuse,
        groups=w.groups,
        critical_delay=w.critical_delay if w.critical_delay is not None else -1,
        noncritical_delay=w.noncritical_delay if w.noncritical_delay is not None else -1,
        critical_ns=w.critical_ns or 0,
        noncritical_ns=w.noncritical_ns or 0,
        cs_lines=w.cs_lines or 0,
        lock_count=w.lock_count or 1,
        warmup_seconds=w.warmup,
        pin=w.pin or "none",
        cs_fence=w.cs_fence,
        work_tag=run_work_tag(cfg, with_sweep=False),
        stagger_ms=stagger_ms,
        low_contention=stagger_ms > 0,
        **tigon,
        bench_variant=_tigon_variant(cfg, tigon) if cfg.is_tigon else "",
        plot=p.layout,
        skip_plotting=p.layout == "none",
        faceted={"faceted": True, "combined": False}.get(p.layout),
        show=p.show,
        scatter=p.scatter,
        max_n_points=p.max_points,
        variability=p.variability,
        speedup=p.speedup is not None,
        speedup_ref=p.speedup,
        heatmap_ref=p.heatmap_ref,
        no_heatmap=not p.heatmap,
        stdev_scale=p.stdev,
        averages=p.averages,
        log_scale=Defaults.LOG_SCALE,
        placement=cfg.memory.placement,
        hardware_cxl=hardware_cxl,
        numa_node=cfg.memory.node,
        numa_nodes=tuple(cfg.memory.nodes) if cfg.memory.nodes else None,
        build_dir=build_dir or default_build_dir(hardware_cxl, resolve_lock_names(cfg.locks)),
        skip_build=skip_build,
        log=getattr(logging, cfg.output.log_level.upper()),
    )


def _tigon_variant(cfg: ExperimentConfig, tigon: dict) -> str:
    """The Tigon workload fragment of data file names."""
    run_seconds = max(1, int(cfg.seconds))
    warmup = tigon_warmup_seconds(cfg.seconds, tigon["tigon_warmup_seconds"])
    if tigon["tigon_partition_ratio"] is not None:
        partition_part = f"partition-ratio-{tigon['tigon_partition_ratio']}"
    elif tigon["tigon_partitions"] is not None:
        partition_part = f"partitions-{tigon['tigon_partitions']}"
    else:
        partition_part = "partitions-auto"
    parts = [
        f"query-{tigon['tigon_query']}",
        f"protocol-{tigon['tigon_protocol']}",
        partition_part,
        f"run-{run_seconds}s",
        f"warmup-{warmup}s",
    ]
    if cfg.bench == "tigon_tpcc":
        parts += [f"neworder-{tigon['tigon_neworder_dist']}", f"payment-{tigon['tigon_payment_dist']}"]
    else:
        parts += [
            f"rw-{tigon['tigon_read_write_ratio']}",
            f"ro-{tigon['tigon_read_only_ratio']}",
            f"cross-{tigon['tigon_cross_ratio']}",
            f"crossparts-{tigon['tigon_cross_partitions']}",
            f"keys-{tigon['tigon_keys']}",
            f"zipf-{tigon['tigon_zipf']:g}",
        ]
    if tigon["tigon_sites"] is not None:
        # Runs recorded before the sites existed injected the latch site only
        # and keep their file names.
        parts.append("sites-" + "+".join(tigon["tigon_sites"]))
    return "-" + "-".join(parts)
