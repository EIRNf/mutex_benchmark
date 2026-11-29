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
    "shim_latch_found_held", "shim_btree_found_held", "file",
]


def write_csv(file_name: str, tigon: dict, shim: dict) -> None:
    """One row per point: Tigon's summary next to the shim's counters (blank when not injected)."""
    rows = []
    for point, summary in sorted(tigon.items()):
        m = _POINT.match(point)
        aborts = summary.get("aborts_per_s", {})
        sites = summary.get("site_stats", {})
        latch, btree = sites.get("latch", {}), sites.get("btree", {})
        shim_sites = shim.get(point, {}).get("sites", {})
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
            "file": point,
        })
    with open(file_name, "w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=CSV_COLUMNS)
        writer.writeheader()
        writer.writerows(rows)
