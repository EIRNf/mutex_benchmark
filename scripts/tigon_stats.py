"""What Tigon reports about one run, beyond its commit count.

Tigon prints, at the end of a run, its averages over the measured seconds:

    average commit: C abort: A (N/L/V), abort_rate: R, ...
    site_stats: sites=latch measured_s=9.000 latch.acquisitions=... ...

The first line is Tigon's own (core/Coordinator.h): commits and aborts per
second, the aborts split into no-retry (the transaction gave up, e.g. an
insert that found no hole), lock (a 2PL conflict: TwoPL is NO_WAIT, so a
conflict is an abort, not a wait) and read validation; abort_rate is
lock aborts / (commits + lock aborts). The second comes from the lock sites
(common/tigon_lock_sites.h): per site, over the same seconds, how often the
synchronization was used and how often it was contended. It is counted the
same way whether a site is on or off, so Tigon's own synchronization and an
injected lock compare directly.

The runner keeps both per point in <logs>/<csv stem>.tigon.json; the run
record collects them into run.json ("tigon_stats") and tigon_stats.csv.

Tigon prints these figures as C++ doubles in the stream's default format, so a
rate of a million or more reads "1.23457e+06": every number here is parsed
with its exponent. (Tigon's "Global Stats: total_commit:" line is the same
per-second rate, summed over coordinators; despite its name, not a total.)

The point's throughput CSV (raw/<stem>.csv, read by the plots and `compare`)
holds commits_per_s x the run's seconds, split over the threads (count_rows).
Runs recorded before 2026-11-30 hold the rate itself there, and 1 for rates
of a million or more (the integer before the exponent); repair_counts
rewrites them from the summaries:

    python -m scripts.tigon_stats repair data/suites/<suite>   # or a run folder
"""

from __future__ import annotations

import csv
import json
import os
import re

SUFFIX = ".tigon.json"
CSV_FILE = "tigon_stats.csv"

_NUMBER = r"([-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?|nan|inf)"
_AVERAGE = re.compile(
    r"average commit:\s*" + _NUMBER + r"\s+abort:\s*" + _NUMBER
    + r"\s*\(\s*" + _NUMBER + r"/" + _NUMBER + r"/" + _NUMBER + r"\s*\),\s*abort_rate:\s*" + _NUMBER
)
_SITE_STATS = re.compile(r"site_stats:(.*)")
_GLOBAL_COMMIT = re.compile(r"total_commit:\s*" + _NUMBER)


def _float(text: str) -> float:
    return float(text)


def parse(text: str) -> dict:
    """Tigon's end-of-run summary from its output (empty if absent)."""
    summary: dict = {}
    matches = list(_AVERAGE.finditer(text))
    if matches:
        commit, abort, no_retry, lock, validation, rate = (_float(g) for g in matches[-1].groups())
        summary["commits_per_s"] = commit
        summary["aborts_per_s"] = {"total": abort, "no_retry": no_retry, "lock": lock, "read_validation": validation}
        summary["abort_rate"] = rate
    site_lines = _SITE_STATS.findall(text)
    if site_lines:
        fields = dict(item.split("=", 1) for item in site_lines[-1].split() if "=" in item)
        sites: dict = {}
        for key, value in fields.items():
            if "." not in key:
                continue
            site, counter = key.split(".", 1)
            sites.setdefault(site, {})[counter] = int(value)
        measured = float(fields.get("measured_s", "nan"))
        latch = sites.get("latch", {})
        if latch.get("acquisitions"):
            latch["contended_share"] = latch.get("contended", 0) / latch["acquisitions"]
        btree = sites.get("btree", {})
        if btree.get("write_locks"):
            btree["lock_waits_per_write_lock"] = btree.get("lock_waits", 0) / btree["write_locks"]
        summary["site_stats"] = {"sites_on": fields.get("sites", ""), "measured_s": measured, **sites}
    return summary


def commits_per_s(text: str) -> float | None:
    """Tigon's commits per second from its output (None if it printed none)."""
    rate = parse(text).get("commits_per_s")
    if rate is not None:
        return rate
    matches = _GLOBAL_COMMIT.findall(text)
    return _float(matches[-1]) if matches else None


def count_rows(rate: float, threads: int, seconds: float) -> bytes:
    """Per-thread CSV rows (thread, seconds, count) holding rate x seconds commits.

    Tigon runs whole seconds (scripts/compare.py run_seconds), and the plots
    sum a point's counts and divide by those seconds, which gives the rate back.
    """
    run_seconds = max(1, int(seconds))
    threads = max(1, threads)
    total = max(0, round(rate * run_seconds))
    share, extra = divmod(total, threads)
    return "".join(
        f"{t},{run_seconds:.6f},{share + (1 if t < extra else 0)}\n" for t in range(threads)
    ).encode("utf-8")


def repair_counts(folder: str) -> tuple[int, int]:
    """Rewrite every Tigon throughput CSV under *folder* from its saved summary.

    *folder* is a run folder (raw/ and logs/ inside) or any folder above
    several, such as a suite. A point keeps its thread count (its rows) and
    seconds; only the counts change. Returns (rewritten, skipped): a point is
    skipped when its summary has no commit rate.
    """
    rewritten = skipped = 0
    for root, dirs, _files in os.walk(folder):
        if "raw" not in dirs or "logs" not in dirs:
            continue
        logs = os.path.join(root, "logs")
        for name in sorted(os.listdir(logs)):
            if not name.endswith(SUFFIX):
                continue
            data_file = os.path.join(root, "raw", name[: -len(SUFFIX)] + ".csv")
            if not os.path.exists(data_file):
                continue
            try:
                with open(os.path.join(logs, name), encoding="utf-8") as handle:
                    rate = json.load(handle).get("commits_per_s")
                with open(data_file, encoding="utf-8") as handle:
                    rows = [line.split(",") for line in handle.read().splitlines() if line.strip()]
                seconds = float(rows[0][1])
            except (OSError, json.JSONDecodeError, IndexError, ValueError):
                rate = None
            if rate is None:
                skipped += 1
                continue
            with open(data_file, "wb") as handle:
                handle.write(count_rows(rate, len(rows), seconds))
            rewritten += 1
    return rewritten, skipped


def path(logs_folder: str, data_file_name: str) -> str:
    stem = os.path.splitext(os.path.basename(data_file_name))[0]
    return os.path.join(logs_folder, stem + SUFFIX)


def save(summary: dict, file_name: str) -> None:
    with open(file_name, "w", encoding="utf-8") as handle:
        json.dump(summary, handle, indent=2)


def collect(logs_folder: str) -> dict:
    """Every point's summary in a run's logs folder, by CSV file name."""
    collected = {}
    try:
        names = sorted(os.listdir(logs_folder))
    except OSError:
        return collected
    for name in names:
        if not name.endswith(SUFFIX):
            continue
        try:
            with open(os.path.join(logs_folder, name), encoding="utf-8") as handle:
                collected[name[: -len(SUFFIX)] + ".csv"] = json.load(handle)
        except (OSError, json.JSONDecodeError):
            continue
    return collected


_POINT = re.compile(r"^(?P<lock>.+?)-tigon_(?:ycsb|tpcc)-.*-rep(?P<rep>\d+)(?:-threads=(?P<threads>\d+))?\.csv$")

CSV_COLUMNS = [
    "lock", "threads", "rep", "commits_per_s", "aborts_per_s", "abort_lock_per_s", "abort_no_retry_per_s",
    "abort_read_validation_per_s", "abort_rate", "latch_acquisitions", "latch_contended", "latch_contended_share",
    "btree_write_locks", "btree_lock_waits", "btree_upgrade_failures", "btree_restarts",
    "shim_latch_found_held", "shim_btree_found_held", "shim_site_path", "shim_max_rss_kb",
    "shim_registered_colocated", "shim_colocated_bytes", "file",
]


def write_csv(file_name: str, tigon: dict, shim: dict) -> None:
    """One row per point: Tigon's summary next to the shim's counters (blank when not injected)."""
    rows = []
    for point, summary in sorted(tigon.items()):
        m = _POINT.match(point)
        aborts = summary.get("aborts_per_s", {})
        sites = summary.get("site_stats", {})
        latch, btree = sites.get("latch", {}), sites.get("btree", {})
        shim_point = shim.get(point, {})
        shim_sites = shim_point.get("sites", {})
        rows.append({
            "lock": m.group("lock") if m else "",
            "threads": (m.group("threads") or "") if m else "",
            "rep": m.group("rep") if m else "",
            "commits_per_s": summary.get("commits_per_s", ""),
            "aborts_per_s": aborts.get("total", ""),
            "abort_lock_per_s": aborts.get("lock", ""),
            "abort_no_retry_per_s": aborts.get("no_retry", ""),
            "abort_read_validation_per_s": aborts.get("read_validation", ""),
            "abort_rate": summary.get("abort_rate", ""),
            "latch_acquisitions": latch.get("acquisitions", ""),
            "latch_contended": latch.get("contended", ""),
            "latch_contended_share": latch.get("contended_share", ""),
            "btree_write_locks": btree.get("write_locks", ""),
            "btree_lock_waits": btree.get("lock_waits", ""),
            "btree_upgrade_failures": btree.get("upgrade_failures", ""),
            "btree_restarts": btree.get("restarts", ""),
            "shim_latch_found_held": shim_sites.get("latch", {}).get("found_held", ""),
            "shim_btree_found_held": shim_sites.get("btree", {}).get("found_held", ""),
            # Since 2026-12-01: the path registered mutexes took (wrapper before),
            # and the process's peak resident memory, locks included.
            "shim_site_path": shim_point.get("site_path", ""),
            "shim_max_rss_kb": shim_point.get("max_rss_kb", ""),
            # Site path colocated: the latches whose lock Tigon gave storage
            # for, and the bytes it gave each (the lock object and its regions).
            "shim_registered_colocated": shim_point.get("registered_colocated", ""),
            "shim_colocated_bytes": shim_point.get("colocated_bytes", ""),
            "file": point,
        })
    with open(file_name, "w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=CSV_COLUMNS)
        writer.writeheader()
        writer.writerows(rows)


def main(argv: list[str] | None = None) -> int:
    import argparse
    parser = argparse.ArgumentParser(
        prog="python -m scripts.tigon_stats",
        description="Rewrite recorded Tigon throughput CSVs from their saved summaries "
                    "(runs recorded before 2026-11-30); then re-plot with `python -m scripts plot`.")
    parser.add_argument("command", choices=["repair"])
    parser.add_argument("folders", nargs="+", help="run or suite folders")
    args = parser.parse_args(argv)
    for folder in args.folders:
        rewritten, skipped = repair_counts(folder)
        print(f"{folder}: rewrote {rewritten} throughput CSVs" + (f", skipped {skipped} without a commit rate" if skipped else ""))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
