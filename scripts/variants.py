"""Compare lock variants with the locks they came from (LOCK_ALIGNMENT_PLAN.md).

    python -m scripts variants SUITE_DIR [--only GLOB ...] [--out DIR]

SUITE_DIR is a max-benchmark throughput suite over threads that holds variants
(mcs+relaxed, ref_litl_mcs; built with -Dinc_variants) and their base locks,
interleaved. Each variant is judged by section 2 of the plan, over the
workloads `contended` and `light`:

  faster   at two neighbouring thread counts of one workload and environment,
           every repetition is above every one of the base lock's and the
           median is at least 5% higher. For an unfair lock a point does not
           count if the last holder took the lock back more often (by 0.02).
  slower   at some point, every repetition is below every one of the base
           lock's and the median is more than 3% lower.
  fair     for FIFO locks, the median Jain index and slowest thread's share
           drop by at most 0.02 at every point. Reported, not judged, for others.

`roof` counts for "slower", except for unfair locks, and never for "faster".

Verdicts: `better` (faster somewhere, slower nowhere), `slower`, `tie` (keeps our
code), `split` (faster in one environment, slower in the other: an option for
the user), `mixed` (both within one environment), `less fair`, `incomplete`
(points the base lock has and the variant has not, or under 5 repetitions).
A verdict is evidence for the user's decision, not a change of any lock.

Writes points.csv (every comparison), verdicts.csv and summary.md to
SUITE_DIR/variants/.
"""

from __future__ import annotations

import os
import re
from dataclasses import dataclass

import numpy as np
import pandas as pd  # pyright: ignore[reportMissingModuleSource]

from .builder import is_lock_variant
from .characterize import load_suite, read_inventory

FASTER, SLOWER, FAIRNESS, REACQUIRE = 1.05, 0.97, 0.02, 0.02
REPETITIONS = 5
JUDGED = ("contended", "light")
OUT_DIR = "variants"
REGISTRY = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                        "lib", "lock", "variants", "registry.hpp")

# Ports have no "+": the locks of ours each is measured against.
PORT_BASES = {
    "ref_litl_spinlock": ["hard_spin", "exp_spin"],
    "ref_litl_backoff": ["ttas", "exp_spin"],
    "ref_litl_ticket": ["ticket"],
    "ref_litl_partitioned": ["ticket"],
    "ref_litl_mcs": ["mcs"],
    "ref_litl_clh": ["clh"],
    "ref_litl_hmcs": ["hmcs"],
    "ref_litl_cptltkt": ["cohortPTicket"],
    "ref_slock_spinlock": ["hard_spin", "exp_spin"],
    "ref_slock_ttas": ["ttas", "exp_spin"],
    "ref_slock_ticket": ["ticket"],
    "ref_slock_alock": ["anderson"],
    "ref_slock_mcs": ["mcs"],
}
# Variants built on another variant, also compared with it.
PREVIOUS_STEP = {
    "hmcs+region": "hmcs+pad",
    "hmcs+l3": "hmcs+region",
    "hmcs+l3x100": "hmcs+l3",
    "cohortPTicket+l3": "cohortPTicket+region",
    "cohortPTicket+l3plain": "cohortPTicket+l3",
    "lamport+split": "lamport+nofast",
    "yang+onefence": "yang+fences",
    "ttas+random": "ttas+now",
}


def registered_variants() -> list[str]:
    with open(REGISTRY, encoding="utf-8") as handle:
        return re.findall(r'X\("([^"]+)"', handle.read())


def bases_of(variant: str) -> list[str]:
    """The locks `variant` is compared with, the one its verdict is about first."""
    if variant in PORT_BASES:
        return PORT_BASES[variant]
    base = [variant.split("+", 1)[0]]
    return base + [PREVIOUS_STEP[variant]] if variant in PREVIOUS_STEP else base


@dataclass
class Result:
    points: pd.DataFrame
    verdicts: pd.DataFrame
    notes: list[str]
    written: list[str]


def compare_points(points: pd.DataFrame, orderings: dict[str, str]) -> pd.DataFrame:
    """One row per variant, base lock, environment, workload and thread count."""
    cells = {key: frame for key, frame in points.groupby(["lock", "environment", "workload", "threads"])}
    rows = []
    for variant in sorted(v for v in points["lock"].unique() if is_lock_variant(v)):
        for base in bases_of(variant):
            ordering = orderings.get(base.split("+", 1)[0], "")
            for (lock, environment, workload, threads), ours in cells.items():
                if lock != base:
                    continue
                theirs = cells.get((variant, environment, workload, threads))
                row = {"variant": variant, "base": base, "ordering": ordering,
                       "environment": environment, "workload": workload, "threads": threads,
                       "base_reps": len(ours), "reps": 0 if theirs is None else len(theirs)}
                if theirs is not None:
                    a, b = theirs["throughput"], ours["throughput"]
                    change = {m: theirs[m].median() - ours[m].median()
                              for m in ("jain", "slowest_share", "reacquire_share")}
                    row |= {"base_median": b.median(), "median": a.median(),
                            "ratio": a.median() / b.median() if b.median() > 0 else np.nan,
                            "above_all": a.min() > b.max(), "below_all": a.max() < b.min(),
                            **{f"{m}_change": value for m, value in change.items()}}
                rows.append(row)
    frame = pd.DataFrame(rows)
    if frame.empty or "ratio" not in frame:
        return frame
    # "contended-cs200ns-ncs1000ns" -> "contended": suites append the declared work.
    kind = frame["workload"].str.partition("-")[0]
    unfair = frame["ordering"] == "unfair"
    frame["above_all"] = frame["above_all"].eq(True)
    frame["below_all"] = frame["below_all"].eq(True)
    more_barging = unfair & (frame["reacquire_share_change"] > REACQUIRE)
    frame["faster"] = (frame["above_all"] & (frame["ratio"] >= FASTER) & ~more_barging
                       & kind.isin(JUDGED))
    frame["slower"] = (frame["below_all"] & (frame["ratio"] < SLOWER)
                       & (kind.isin(JUDGED) | ((kind == "roof") & ~unfair)))
    frame["judged"] = kind.isin(JUDGED)
    frame["less_fair"] = ((frame["ordering"] == "FIFO") & kind.isin((*JUDGED, "roof"))
                          & ((frame["jain_change"] < -FAIRNESS) | (frame["slowest_share_change"] < -FAIRNESS)))
    return frame


def _neighbours(frame: pd.DataFrame) -> bool:
    """Two neighbouring thread counts of one workload are faster."""
    for _, sweep in frame.sort_values("threads").groupby("workload"):
        flags = sweep["faster"].to_numpy()
        if (flags[1:] & flags[:-1]).any():
            return True
    return False


def judge(comparisons: pd.DataFrame) -> pd.DataFrame:
    rows = []
    for (variant, base), frame in comparisons.groupby(["variant", "base"], sort=False):
        faster = [e for e, part in frame.groupby("environment") if _neighbours(part)]
        slower = sorted(frame.loc[frame["slower"], "environment"].unique())
        missing = int((frame["reps"] < frame["base_reps"]).sum())
        few = int((frame[["reps", "base_reps"]].min(axis=1) < REPETITIONS).sum())
        if frame["less_fair"].any():
            verdict = "less fair"
        elif set(faster) & set(slower):
            verdict = "mixed"
        elif faster and slower:
            verdict = "split"
        elif slower:
            verdict = "slower"
        else:
            verdict = "better" if faster else "tie"
        if missing or few:
            verdict = f"incomplete ({verdict})"
        judged = frame[frame["judged"]]
        if judged["ratio"].notna().sum() == 0:
            verdict = "NOT JUDGED (no contended or light points)"
        rows.append({
            "variant": variant, "base": base, "verdict": verdict,
            "faster_in": " ".join(faster), "slower_in": " ".join(slower),
            "faster_points": int(frame["faster"].sum()), "slower_points": int(frame["slower"].sum()),
            "less_fair_points": int(frame["less_fair"].sum()), "points": len(frame),
            "missing_points": missing, "points_under_5_reps": few,
            "geomean_ratio": float(np.exp(np.log(judged["ratio"].dropna()).mean())) if len(judged) else np.nan,
            "best_ratio": judged["ratio"].max(), "worst_ratio": judged["ratio"].min(),
        })
    return pd.DataFrame(rows)


def _summary(name: str, comparisons: pd.DataFrame, verdicts: pd.DataFrame, notes: list[str]) -> str:
    lines = [f"# Lock variants: {name}", "",
             "Verdicts by section 2 of LOCK_ALIGNMENT_PLAN.md (see scripts/variants.py). Ratios are "
             "variant / base of the median throughput, over `contended` and `light`. `+now` variants "
             "are our locks rebuilt from the variant's template: anything but a tie there means the "
             "comparison measures the template.", ""]
    lines += [f"- {note}" for note in notes] + ([""] if notes else [])
    lines += ["| Variant | Against | Verdict | Faster in | Slower in | Geomean | Best | Worst |",
              "|---|---|---|---|---|---|---|---|"]
    for row in verdicts.itertuples():
        lines.append(f"| `{row.variant}` | `{row.base}` | {row.verdict} | {row.faster_in or '-'} | "
                     f"{row.slower_in or '-'} | {row.geomean_ratio:.2f} | {row.best_ratio:.2f} | {row.worst_ratio:.2f} |")
    for (environment, workload), frame in comparisons.groupby(["environment", "workload"]):
        table = frame.pivot_table(index=["variant", "base"], columns="threads", values="ratio", sort=False)
        marks = frame.assign(mark=np.select([frame["faster"], frame["slower"]], ["+", "-"], "")) \
            .pivot_table(index=["variant", "base"], columns="threads", values="mark", aggfunc="first", sort=False)
        lines += ["", f"## {environment}/{workload}" if environment else f"## {workload}", "",
                  "Median ratio per thread count; `+` faster and `-` slower by the rule.", "",
                  "| Variant | Against | " + " | ".join(str(t) for t in table.columns) + " |",
                  "|---|---|" + "---|" * len(table.columns)]
        for (variant, base), values in table.iterrows():
            cells = [f"{v:.2f}{marks.loc[(variant, base), t]}" if pd.notna(v) else "" for t, v in values.items()]
            lines.append(f"| `{variant}` | `{base}` | " + " | ".join(cells) + " |")
    return "\n".join(lines) + "\n"


def compare_variants(suite_dir: str, *, only=(), out_dir: str | None = None) -> Result:
    regimes, points, notes = load_suite(suite_dir, only)
    present = set(points["lock"])
    for variant in sorted(filter(is_lock_variant, present)):
        absent = [base for base in bases_of(variant) if base not in present]
        if absent:
            notes.append(f"{variant}: not compared with {', '.join(absent)} (not in the suite)")
    for regime in regimes:
        if regime.failures:
            notes.append(f"{regime.label}: {len(regime.failures)} failed executions: "
                         + ", ".join(sorted(regime.failures)[:5]) + (", ..." if len(regime.failures) > 5 else ""))
    orderings = {name: row["ordering"] for name, row in read_inventory().items()}
    comparisons = compare_points(points, orderings)
    if comparisons.empty or "ratio" not in comparisons:
        from .config import ConfigError
        raise ConfigError("no variant in this suite has its base lock beside it")
    verdicts = judge(comparisons)
    out_dir = out_dir or os.path.join(suite_dir, OUT_DIR)
    os.makedirs(out_dir, exist_ok=True)
    written = []
    for name, frame in (("points.csv", comparisons), ("verdicts.csv", verdicts)):
        written.append(os.path.join(out_dir, name))
        frame.to_csv(written[-1], index=False)
    written.append(os.path.join(out_dir, "summary.md"))
    with open(written[-1], "w", encoding="utf-8") as handle:
        handle.write(_summary(os.path.basename(os.path.abspath(suite_dir)), comparisons, verdicts, notes))
    return Result(comparisons, verdicts, notes, written)
