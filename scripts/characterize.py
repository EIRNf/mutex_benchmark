"""Characterize every lock of a max-benchmark suite: profiles, groups, champions.

    python -m scripts characterize SUITE_DIR [--out DIR] [--only GLOB] [--clusters N]

LOCK_PERFORMANCE_PLAN.md Phase 7, for suites like
experiments/suites/lock_characterization.toml: max throughput runs, one per
environment (where the lock's memory lives) and workload (how much work
surrounds each acquisition), each sweeping the thread count over the same
locks. Writes to SUITE_DIR/characterize/:

  points.csv     one row per execution: throughput and fairness
  profiles.csv   one row per environment x workload x lock: single-thread
                 cost, saturation cost, peak, SMT and oversubscription
                 behaviour, fairness, and a relative score (below)
  champions.csv  per environment x workload x family: the best lock, the
                 runner-up and whether the two are within noise
  families.csv   per family: the lock with the best score over every regime
                 (the proposed champions set), and per environment
  clusters.csv   per lock: the behaviour group the data puts it in, beside
                 its family, ordering guarantee and wait policy
  summary.md     the report
  map-<environment>-<workload>.png   single-thread cost against cost per
                 acquisition at saturation, coloured by family
  scores.png     every lock's score in every regime

The score of a lock in one regime (environment x workload) is the geometric
mean, over the thread counts, of its throughput divided by the median lock's
throughput at that point: 1 is typical, 2 twice as fast as the median lock.
Its score over all regimes is the geometric mean of those. Throughput is the
total over all threads divided by the run's seconds, median over
repetitions. "Within noise" means the two scores differ by less than the
larger of the two locks' median spread over repetitions ((max - min) /
median), and at least 2%.

Families, ordering guarantees and wait policies come from
inventory/lock_inventory.csv (the Phase 1 inventory). Behaviour groups come
from the data alone: average-linkage clustering of each lock's log relative
throughput at every point, compared with the families by the adjusted Rand
index (1 = the same partition, 0 = no better than chance). A lock grouped
away from most of its family is listed as a finding to explain.
"""

from __future__ import annotations

import csv
import math
import os
from dataclasses import dataclass, field

import numpy as np
import pandas as pd  # pyright: ignore[reportMissingModuleSource]

from .config import CONFIG_FILE, ConfigError, ExperimentConfig, RunPaths, load_config
from .fairness import execution_metrics
from .rundir import read_json, read_record
from .settings import resolve_run
from .suite import SUITE_RECORD, run_matches

INVENTORY_CSV = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                             "inventory", "lock_inventory.csv")
OUT_DIR = "characterize"
MIN_NOISE = 0.02
FAIR_JAIN = 0.9

POINT_COLUMNS = ["environment", "workload", "lock", "threads", "rep", "throughput",
                 "jain", "slowest_share", "reacquire_share"]


@dataclass
class Regime:
    """One run of the suite: an environment and a workload."""
    key: str
    environment: str
    workload: str
    cfg: ExperimentConfig
    status: str
    cores: int | None          # physical cores of the pinning order (run.json)
    cpus: int | None           # CPUs of the pinning order
    failures: dict = field(default_factory=dict)   # data file -> reason

    @property
    def label(self) -> str:
        return f"{self.environment}/{self.workload}" if self.environment else self.workload


@dataclass
class Characterization:
    regimes: list[Regime]
    points: pd.DataFrame
    profiles: pd.DataFrame
    champions: pd.DataFrame
    families: pd.DataFrame
    clusters: pd.DataFrame
    agreement: dict            # attribute -> adjusted Rand index
    notes: list[str]
    out_dir: str
    written: list[str]


# --------------------------------------------------------------------------
# Loading
# --------------------------------------------------------------------------

def read_inventory(path: str = INVENTORY_CSV) -> dict[str, dict]:
    """name -> family, ordering, wait, rmw_free from the lock inventory."""
    try:
        with open(path, encoding="utf-8", newline="") as handle:
            return {
                row["name"]: {
                    "family": row.get("family") or "unknown",
                    "ordering": row.get("ordering") or "",
                    "wait": row.get("wait") or "",
                    "rmw_free": (row.get("rmw_free") or "").lower() == "true",
                }
                for row in csv.DictReader(handle)
            }
    except OSError:
        return {}


def _topology(record: dict) -> tuple[int | None, int | None]:
    """(physical cores, CPUs) of the run's pinning record, or (None, None)."""
    pinning = record.get("pinning") or {}
    rows = pinning.get("topology") or []
    columns = pinning.get("topology_columns") or ["cpu", "package", "core", "smt", "node"]
    if not rows:
        return None, None
    index = {name: i for i, name in enumerate(columns)}
    cores = {(row[index["package"]], row[index["core"]]) for row in rows}
    return len(cores), len(rows)


def _load_points(regime: Regime, run_dir: str) -> pd.DataFrame:
    from .dataloader import load_data_iter

    run = resolve_run(regime.cfg, RunPaths.for_existing_run(run_dir))
    seconds = float(regime.cfg.seconds)
    rows = []
    for lock, df in load_data_iter(run):
        for (threads, rep), point in df.groupby(["threads", "run"]):
            counts = point["# Iterations"].to_numpy()
            reacquires = point["Reacquires"].sum() if "Reacquires" in point else None
            metrics = execution_metrics(counts, reacquires)
            rows.append({
                "environment": regime.environment, "workload": regime.workload, "lock": lock,
                "threads": int(threads), "rep": int(rep),
                "throughput": float(counts.sum()) / seconds,
                "jain": metrics["jain"], "slowest_share": metrics["slowest_share"],
                "reacquire_share": metrics["reacquire_share"],
            })
    return pd.DataFrame(rows, columns=POINT_COLUMNS)


def load_suite(suite_dir: str, only=()) -> tuple[list[Regime], pd.DataFrame, list[str]]:
    record = read_json(os.path.join(suite_dir, SUITE_RECORD))
    if record is None:
        raise ConfigError(f"{suite_dir} has no readable {SUITE_RECORD}; it is not a suite folder")
    regimes, frames, notes = [], [], []
    for entry in record.get("runs", []):
        key, experiment, environment = entry["key"], entry["experiment"], entry.get("environment")
        if only and not run_matches(only, key, experiment, environment):
            continue
        run_dir = os.path.join(suite_dir, *key.split("/"))
        run_record = read_record(run_dir)
        if run_record is None:
            notes.append(f"{key}: skipped, not run yet")
            continue
        cfg = load_config(os.path.join(run_dir, CONFIG_FILE))
        if cfg.bench != "max" or cfg.capture != "throughput" or cfg.sweep is None \
                or cfg.sweep.var != "threads":
            notes.append(f"{key}: skipped, not a max throughput sweep over threads")
            continue
        status = run_record.get("status", "unknown")
        if status != "complete":
            notes.append(f"{key}: included with the data it wrote (status {status})")
        cores, cpus = _topology(run_record)
        failures = (run_record.get("data_points") or {}).get("failures") or {}
        regime = Regime(key, environment or "", experiment, cfg, status, cores, cpus, dict(failures))
        regimes.append(regime)
        frames.append(_load_points(regime, run_dir))
    if not regimes:
        raise ConfigError("nothing to characterize: " + ("; ".join(notes) or "no runs selected"))
    points = pd.concat(frames, ignore_index=True) if frames else pd.DataFrame(columns=POINT_COLUMNS)
    return regimes, points, notes


# --------------------------------------------------------------------------
# Profiles and scores
# --------------------------------------------------------------------------

def _geomean(values) -> float:
    values = [v for v in values if v is not None and np.isfinite(v) and v > 0]
    return float(math.exp(sum(math.log(v) for v in values) / len(values))) if values else float("nan")


def point_medians(points: pd.DataFrame) -> pd.DataFrame:
    """Median over repetitions per point, its spread, and its throughput relative to the median lock."""
    keys = ["environment", "workload", "lock", "threads"]
    grouped = points.groupby(keys)
    med = grouped[["throughput", "jain", "slowest_share", "reacquire_share"]].median()
    spread = grouped["throughput"].agg(lambda s: (s.max() - s.min()) / s.median() if s.median() > 0 else np.nan)
    med["spread"] = spread
    med["reps"] = grouped.size()
    med = med.reset_index()
    typical = med.groupby(["environment", "workload", "threads"])["throughput"].transform("median")
    med["relative"] = med["throughput"] / typical
    return med


def _at(series: pd.Series, limit: int | None, *, above: bool = False):
    """The value at the largest thread count <= limit (or the smallest > limit)."""
    if limit is None or series.empty:
        return None, np.nan
    if above:
        chosen = [t for t in series.index if t > limit]
        threads = min(chosen) if chosen else None
    else:
        chosen = [t for t in series.index if t <= limit]
        threads = max(chosen) if chosen else None
    return (threads, float(series[threads])) if threads is not None else (None, np.nan)


def build_profiles(regimes: list[Regime], med: pd.DataFrame, inventory: dict) -> pd.DataFrame:
    rows = []
    by_regime = {(r.environment, r.workload): r for r in regimes}
    for (environment, workload, lock), frame in med.groupby(["environment", "workload", "lock"]):
        regime = by_regime[(environment, workload)]
        frame = frame.set_index("threads").sort_index()
        thr = frame["throughput"]
        facts = inventory.get(lock, {})
        cores_t, cores_thr = _at(thr, regime.cores)
        cpus_t, cpus_thr = _at(thr, regime.cpus)
        over_t, over_thr = _at(thr, regime.cpus, above=True)
        one = float(thr[1]) if 1 in thr.index else np.nan
        peak_threads = int(thr.idxmax()) if len(thr) else None
        peak = float(thr.max()) if len(thr) else np.nan
        missing = sum(1 for name in regime.failures if os.path.basename(name).startswith(f"{lock}-"))
        rows.append({
            "environment": environment, "workload": workload, "lock": lock,
            "family": facts.get("family", "unknown"), "ordering": facts.get("ordering", ""),
            "wait": facts.get("wait", ""), "rmw_free": facts.get("rmw_free", False),
            "single_ns": 1e9 / one if one > 0 else np.nan,
            "peak_mops": peak / 1e6, "peak_threads": peak_threads,
            "cores_threads": cores_t, "cores_mops": cores_thr / 1e6 if cores_t else np.nan,
            "saturated_ns": 1e9 / cores_thr if cores_t and cores_thr > 0 else np.nan,
            "smt_ratio": cpus_thr / cores_thr if cores_t and cpus_t and cpus_t != cores_t and cores_thr > 0 else np.nan,
            "oversub_threads": over_t,
            "oversub_ratio": over_thr / peak if over_t and peak > 0 else np.nan,
            "jain_cores": float(frame["jain"].get(cores_t, np.nan)) if cores_t else np.nan,
            "slowest_cores": float(frame["slowest_share"].get(cores_t, np.nan)) if cores_t else np.nan,
            "reacquire_cores": float(frame["reacquire_share"].get(cores_t, np.nan)) if cores_t else np.nan,
            "score": _geomean(frame["relative"]),
            "spread": float(frame["spread"].median()),
            "points": int(len(frame)),
            "failed_points": missing,
        })
    profiles = pd.DataFrame(rows)
    if not profiles.empty:
        profiles = profiles.sort_values(["environment", "workload", "family", "score"],
                                        ascending=[True, True, True, False], ignore_index=True)
    return profiles


def _noise(a: pd.Series, b: pd.Series | None) -> float:
    values = [a["spread"]] + ([b["spread"]] if b is not None else [])
    values = [v for v in values if v is not None and np.isfinite(v)]
    return max([MIN_NOISE, *values])


def build_champions(profiles: pd.DataFrame) -> pd.DataFrame:
    rows = []
    for (environment, workload, family), frame in profiles.groupby(["environment", "workload", "family"]):
        ranked = frame.sort_values("score", ascending=False)
        best = ranked.iloc[0]
        second = ranked.iloc[1] if len(ranked) > 1 else None
        gap = best["score"] / second["score"] if second is not None and second["score"] > 0 else np.nan
        rows.append({
            "environment": environment, "workload": workload, "family": family,
            "champion": best["lock"], "score": best["score"],
            "runner_up": second["lock"] if second is not None else "",
            "runner_up_score": second["score"] if second is not None else np.nan,
            "gap": gap,
            "tie": bool(second is not None and np.isfinite(gap) and gap - 1 < _noise(best, second)),
            "locks": int(len(frame)),
        })
    return pd.DataFrame(rows)


def build_families(profiles: pd.DataFrame) -> pd.DataFrame:
    """Per family: the best lock over every regime, and over each environment."""
    overall = profiles.groupby(["family", "lock"])["score"].apply(_geomean).rename("score").reset_index()
    per_env = profiles.groupby(["family", "lock", "environment"])["score"].apply(_geomean).reset_index()
    wins = profiles.loc[profiles.groupby(["environment", "workload", "family"])["score"].idxmax()]
    win_count = wins.groupby(["family", "lock"]).size()
    regimes = profiles.groupby(["environment", "workload"]).ngroups
    rows = []
    for family, frame in overall.groupby("family"):
        ranked = frame.sort_values("score", ascending=False)
        best = ranked.iloc[0]
        second = ranked.iloc[1] if len(ranked) > 1 else None
        row = {
            "family": family, "champion": best["lock"], "score": best["score"],
            "regimes_won": int(win_count.get((family, best["lock"]), 0)), "regimes": regimes,
            "runner_up": second["lock"] if second is not None else "",
            "runner_up_score": second["score"] if second is not None else np.nan,
            "locks": int(len(frame)),
        }
        for environment, env_frame in per_env[per_env["family"] == family].groupby("environment"):
            top = env_frame.sort_values("score", ascending=False).iloc[0]
            row[f"champion_{environment}"] = top["lock"]
        rows.append(row)
    families = pd.DataFrame(rows)
    return families.sort_values("score", ascending=False, ignore_index=True) if not families.empty else families


# --------------------------------------------------------------------------
# Behaviour groups
# --------------------------------------------------------------------------

def _features(med: pd.DataFrame) -> pd.DataFrame:
    """Per lock: log2 relative throughput at every (environment, workload, threads)."""
    table = med.pivot_table(index="lock", columns=["environment", "workload", "threads"],
                            values="relative", aggfunc="first")
    return np.log2(table)


def _distances(features: np.ndarray) -> np.ndarray:
    """Root-mean-square difference over the points both locks have."""
    n = len(features)
    dist = np.zeros((n, n))
    for i in range(n):
        for j in range(i + 1, n):
            both = ~np.isnan(features[i]) & ~np.isnan(features[j])
            d = float(np.sqrt(np.mean((features[i][both] - features[j][both]) ** 2))) if both.any() else np.inf
            dist[i, j] = dist[j, i] = d
    return dist


def agglomerate(dist: np.ndarray, k: int) -> list[int]:
    """Average-linkage agglomerative clustering into k groups; labels in order of first member."""
    n = len(dist)
    clusters = {i: [i] for i in range(n)}
    k = max(1, min(k, n))
    while len(clusters) > k:
        best, pair = np.inf, None
        keys = sorted(clusters)
        for a_index, a in enumerate(keys):
            for b in keys[a_index + 1:]:
                d = float(np.mean(dist[np.ix_(clusters[a], clusters[b])]))
                if d < best:
                    best, pair = d, (a, b)
        if pair is None:
            break
        a, b = pair
        clusters[a].extend(clusters.pop(b))
    labels = [0] * n
    for label, members in enumerate(sorted(clusters.values(), key=min)):
        for member in members:
            labels[member] = label
    return labels


def adjusted_rand_index(a, b) -> float:
    """Agreement of two partitions: 1 identical, about 0 for chance."""
    table = pd.crosstab(pd.Series(list(a), name="a"), pd.Series(list(b), name="b")).to_numpy()
    n = table.sum()
    if n < 2:
        return float("nan")
    comb = lambda x: x * (x - 1) / 2.0  # noqa: E731
    index = comb(table).sum()
    rows, cols = comb(table.sum(axis=1)).sum(), comb(table.sum(axis=0)).sum()
    expected = rows * cols / comb(n)
    maximum = (rows + cols) / 2.0
    return float((index - expected) / (maximum - expected)) if maximum != expected else 1.0


def build_clusters(med: pd.DataFrame, inventory: dict, k: int | None) -> tuple[pd.DataFrame, dict]:
    features = _features(med)
    locks = list(features.index)
    if len(locks) < 3:
        return pd.DataFrame(columns=["lock", "cluster", "family", "ordering", "wait", "outlier",
                                     "family_split"]), {}
    families = [inventory.get(lock, {}).get("family", "unknown") for lock in locks]
    k = k or len(set(families))
    labels = agglomerate(_distances(features.to_numpy(dtype=float)), k)
    frame = pd.DataFrame({
        "lock": locks, "cluster": labels, "family": families,
        "ordering": [inventory.get(lock, {}).get("ordering", "") for lock in locks],
        "wait": [inventory.get(lock, {}).get("wait", "") for lock in locks],
    })
    # An outlier sits outside the group that holds most (more than half) of
    # its family. A family with no such group is "split" instead.
    modal, majority = {}, {}
    for family, clusters in frame.groupby("family")["cluster"]:
        counts = clusters.value_counts()
        modal[family] = counts.index[0]
        majority[family] = counts.iloc[0] * 2 > len(clusters)
    frame["outlier"] = [
        bool(majority[family] and cluster != modal[family])
        for cluster, family in zip(frame["cluster"], frame["family"])
    ]
    frame["family_split"] = [not majority[family] for family in frame["family"]]
    agreement = {attribute: adjusted_rand_index(frame["cluster"], frame[attribute])
                 for attribute in ("family", "ordering", "wait")}
    return frame.sort_values(["cluster", "family", "lock"], ignore_index=True), agreement


# --------------------------------------------------------------------------
# Figures and report
# --------------------------------------------------------------------------

def _pyplot():
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    return plt


def _family_colors(families) -> dict:
    palette = ["#2f6db3", "#d1662b", "#3f9b57", "#c23b4b", "#7b5cb8", "#8c6239",
               "#d17cb0", "#6f6f6f", "#a8a12f", "#2fa3b3", "#444444"]
    return {family: palette[i % len(palette)] for i, family in enumerate(sorted(set(families)))}


def plot_map(profiles: pd.DataFrame, champions: set, path: str, title: str, written: list[str]):
    frame = profiles.dropna(subset=["single_ns", "saturated_ns"])
    if frame.empty:
        return
    plt = _pyplot()
    colors = _family_colors(profiles["family"])
    fig, ax = plt.subplots(figsize=(9, 7))
    for family, group in frame.groupby("family"):
        fair = group["jain_cores"] >= FAIR_JAIN
        ax.scatter(group.loc[fair, "single_ns"], group.loc[fair, "saturated_ns"], s=36,
                   color=colors[family], label=family, edgecolors="none")
        ax.scatter(group.loc[~fair, "single_ns"], group.loc[~fair, "saturated_ns"], s=36,
                   facecolors="none", edgecolors=colors[family])
    for _, row in frame[frame["lock"].isin(champions)].iterrows():
        ax.annotate(row["lock"], (row["single_ns"], row["saturated_ns"]), fontsize=7,
                    xytext=(4, 3), textcoords="offset points")
    ax.set_xscale("log")
    ax.set_yscale("log")
    ax.set_xlabel("one thread: ns per acquisition (lower is better)")
    ax.set_ylabel("all cores: ns per acquisition, whole machine (lower is better)")
    ax.set_title(f"{title}\nfilled: fair at all cores (Jain >= {FAIR_JAIN}); labelled: family champions")
    ax.grid(True, which="both", alpha=0.25)
    ax.legend(fontsize=7, loc="best", frameon=False)
    fig.tight_layout()
    fig.savefig(path, dpi=150)
    plt.close(fig)
    written.append(path)


def plot_scores(profiles: pd.DataFrame, families: pd.DataFrame, path: str, written: list[str]):
    if profiles.empty:
        return
    plt = _pyplot()
    profiles = profiles.assign(regime=profiles["environment"] + "/" + profiles["workload"])
    table = profiles.pivot_table(index="lock", columns="regime", values="score", aggfunc="first")
    overall = profiles.groupby("lock")["score"].apply(_geomean)
    family_of = profiles.drop_duplicates("lock").set_index("lock")["family"]
    family_rank = {f: i for i, f in enumerate(families["family"])} if not families.empty else {}
    order = sorted(table.index, key=lambda lock: (family_rank.get(family_of[lock], 99), -overall[lock]))
    table = np.log2(table.loc[order])
    fig, ax = plt.subplots(figsize=(1.4 * table.shape[1] + 3, 0.22 * len(order) + 1.5))
    extent = float(np.nanmax(np.abs(table.to_numpy()))) if table.size else 1.0
    image = ax.imshow(table.to_numpy(), aspect="auto", cmap="RdBu", vmin=-extent, vmax=extent)
    ax.set_yticks(range(len(order)), [f"{lock}  ({family_of[lock]})" for lock in order], fontsize=7)
    ax.set_xticks(range(table.shape[1]), table.columns, rotation=30, ha="right", fontsize=8)
    fig.colorbar(image, ax=ax, label="log2 score (0 = the median lock)")
    ax.set_title("Score per regime (geometric mean over thread counts of throughput / median lock)")
    fig.tight_layout()
    fig.savefig(path, dpi=150)
    plt.close(fig)
    written.append(path)


def _fmt(value, digits=2) -> str:
    if value is None or (isinstance(value, float) and not np.isfinite(value)):
        return ""
    return f"{value:.{digits}f}" if isinstance(value, float) else str(value)


def write_summary(result: Characterization, suite_name: str, path: str):
    regimes = result.regimes
    profiles, champions, families = result.profiles, result.champions, result.families
    lines = [f"# Lock characterization: {suite_name}", ""]
    lines.append(
        f"{profiles['lock'].nunique() if not profiles.empty else 0} locks, "
        f"{len(regimes)} regimes ({', '.join(r.label for r in regimes)}), "
        f"{len(result.points)} executions. Score = geometric mean over thread counts of "
        "throughput / the median lock's (1 = typical). Ties are within the two locks' "
        "repetition spread.")
    lines.append("")
    lines.append("## Proposed champions (one per family)")
    lines.append("")
    environments = list(dict.fromkeys(r.environment for r in regimes if r.environment))
    header = ["family", "champion", "score", "regimes won", "runner-up (score)"] + \
        [f"best in {e}" for e in environments]
    lines.append("| " + " | ".join(header) + " |")
    lines.append("|" + "---|" * len(header))
    for _, row in families.iterrows():
        cells = [row["family"], f"`{row['champion']}`", _fmt(row["score"]),
                 f"{row['regimes_won']}/{row['regimes']}",
                 f"`{row['runner_up']}` ({_fmt(row['runner_up_score'])})" if row["runner_up"] else ""]
        cells += [f"`{row.get(f'champion_{e}', '')}`" for e in environments]
        lines.append("| " + " | ".join(str(c) for c in cells) + " |")
    lines.append("")
    lines.append("## Winners per regime")
    lines.append("")
    for (environment, workload), frame in profiles.groupby(["environment", "workload"]):
        top = frame.sort_values("score", ascending=False).head(5)
        fair = frame[frame["jain_cores"] >= FAIR_JAIN].sort_values("score", ascending=False).head(1)
        label = f"{environment}/{workload}" if environment else workload
        best = ", ".join(f"`{r.lock}` {r.score:.2f}" for r in top.itertuples())
        fair_text = f"; best fair (Jain >= {FAIR_JAIN} at all cores): `{fair.iloc[0]['lock']}` " \
                    f"{fair.iloc[0]['score']:.2f}" if not fair.empty else ""
        lines.append(f"- **{label}**: {best}{fair_text}")
    lines.append("")
    ties = champions[champions["tie"]]
    if not ties.empty:
        lines.append("Family champions within noise of their runner-up:")
        lines.append("")
        for row in ties.itertuples():
            label = f"{row.environment}/{row.workload}" if row.environment else row.workload
            lines.append(f"- {label}, {row.family}: `{row.champion}` and "
                         f"`{row.runner_up}` ({row.gap:.3f}x)")
        lines.append("")
    lines.append("## Behaviour groups")
    lines.append("")
    if result.clusters.empty:
        lines.append("Too few locks to group.")
    else:
        agreement = ", ".join(f"{k} {v:.2f}" for k, v in result.agreement.items() if np.isfinite(v))
        lines.append(f"Agreement of the data's groups with the inventory (adjusted Rand index): {agreement}.")
        lines.append("")
        lines.append("| group | locks | families |")
        lines.append("|---|---|---|")
        for cluster, frame in result.clusters.groupby("cluster"):
            mix = frame["family"].value_counts()
            lines.append(f"| {cluster} | {', '.join(f'`{l}`' for l in frame['lock'])} | "
                         f"{', '.join(f'{f} {n}' for f, n in mix.items())} |")
        outliers = result.clusters[result.clusters["outlier"]]
        lines.append("")
        if not outliers.empty:
            lines.append("Locks grouped away from most of their family (each a finding to explain):")
            lines.append("")
            for row in outliers.itertuples():
                lines.append(f"- `{row.lock}` ({row.family}, {row.ordering}, {row.wait}): group {row.cluster}")
            lines.append("")
        split = result.clusters[result.clusters["family_split"]]
        if not split.empty:
            lines.append("Families with no group holding most of their locks:")
            lines.append("")
            for family, frame in split.groupby("family"):
                where = ", ".join(f"`{r.lock}` ({r.cluster})" for r in frame.itertuples())
                lines.append(f"- {family}: {where}")
            lines.append("")
    lines.append("## Within each family")
    lines.append("")
    overall = profiles.groupby(["family", "lock"])["score"].apply(_geomean).reset_index()
    for family, frame in overall.groupby("family"):
        ranked = frame.sort_values("score", ascending=False)
        best, worst = ranked.iloc[0], ranked.iloc[-1]
        spread = best["score"] / worst["score"] if worst["score"] > 0 else float("nan")
        lines.append(f"- {family} ({len(ranked)}): " + ", ".join(
            f"`{r.lock}` {r.score:.2f}" for r in ranked.itertuples()) +
            (f"; best/worst {spread:.2f}x" if len(ranked) > 1 else ""))
    lines.append("")
    failed = [(r.label, name, reason) for r in regimes for name, reason in r.failures.items()]
    lines.append("## Failed or hung points")
    lines.append("")
    if failed:
        for label, name, reason in failed[:100]:
            lines.append(f"- {label}: {name}: {reason}")
        if len(failed) > 100:
            lines.append(f"- ... and {len(failed) - 100} more (each run's run.json)")
    else:
        lines.append("None.")
    if result.notes:
        lines.append("")
        lines.append("## Notes")
        lines.append("")
        lines.extend(f"- {note}" for note in result.notes)
    with open(path, "w", encoding="utf-8") as handle:
        handle.write("\n".join(lines) + "\n")


def characterize_suite(suite_dir: str, *, only=(), out_dir: str | None = None,
                       clusters: int | None = None, inventory_path: str = INVENTORY_CSV) -> Characterization:
    regimes, points, notes = load_suite(suite_dir, only)
    inventory = read_inventory(inventory_path)
    unknown = sorted(set(points["lock"]) - set(inventory))
    if unknown:
        notes.append(f"not in the inventory (family unknown): {', '.join(unknown)}")
    med = point_medians(points) if not points.empty else points
    profiles = build_profiles(regimes, med, inventory) if not points.empty else pd.DataFrame()
    champions = build_champions(profiles) if not profiles.empty else pd.DataFrame()
    families = build_families(profiles) if not profiles.empty else pd.DataFrame()
    cluster_frame, agreement = build_clusters(med, inventory, clusters) if not points.empty \
        else (pd.DataFrame(), {})

    out_dir = out_dir or os.path.join(suite_dir, OUT_DIR)
    os.makedirs(out_dir, exist_ok=True)
    written = []
    for name, frame in (("points.csv", points), ("profiles.csv", profiles), ("champions.csv", champions),
                        ("families.csv", families), ("clusters.csv", cluster_frame)):
        path = os.path.join(out_dir, name)
        frame.to_csv(path, index=False)
        written.append(path)
    result = Characterization(regimes, points, profiles, champions, families, cluster_frame,
                              agreement, notes, out_dir, written)
    if not profiles.empty:
        champion_set = set(families["champion"])
        for (environment, workload), frame in profiles.groupby(["environment", "workload"]):
            name = f"map-{environment}-{workload}.png" if environment else f"map-{workload}.png"
            plot_map(frame, champion_set, os.path.join(out_dir, name),
                     f"{environment}/{workload}" if environment else workload, written)
        plot_scores(profiles, families, os.path.join(out_dir, "scores.png"), written)
    record = read_json(os.path.join(suite_dir, SUITE_RECORD)) or {}
    summary = os.path.join(out_dir, "summary.md")
    write_summary(result, record.get("name", os.path.basename(suite_dir.rstrip("/"))), summary)
    written.append(summary)
    return result
