"""The preload shim's settings when the harness injects a lock into Tigon.

The shim (preload/pthread_lock_shim.cpp, started through scripts/with_lock.sh)
replaces the pthread mutexes Tigon creates at its lock sites
(``tigon.sites``; apps/tigon_db_bench/tigon/common/tigon_lock_sites.h). For a
run recorded since 2026-11-28:

- only the mutexes a site registers are claimed (``MUTEX_SHIM_SCOPE=registered``),
  each when Tigon creates it, so the lock state is built while the database
  loads rather than on first use inside the measured window;
- each lock is sized for the threads that can hold it: the workers, plus
  headroom for the main thread (``max_threads``); Tigon's loader threads are
  joined before the workers start, and their ids are reused;
- the shim's own full fences around each acquisition are off for locks that
  passed the fence-free check (inventory/fence_check.toml) under
  ``shim_fence = "auto"``;
- the shim writes its counters next to the point's logs (``<stem>.shim.txt``),
  which the run record collects into run.json;
- a lock that cannot be many independent locks is left out of the run
  (``tigon_unusable``): Tigon creates one latch per record and one per
  B+-tree node, and the B+-tree holds two node latches at once;
- since 2026-12-01, each registered mutex reaches its lock through a site
  path (``MUTEX_SHIM_SITE_PATH``, the shim's header comment): ``inline`` (the
  lock built in the mutex itself), ``direct`` (the mutex points to the lock),
  ``colocated`` (the lock built in storage Tigon allocates after each record's
  metadata; patch 0004) or ``wrapper`` (every earlier run: mutex -> ShimMutex
  -> lock). A lock name in the selection may name one, ``exp_spin@wrapper``; a
  bare name takes ``auto``: inline where the lock fits (the user, 2026-12-01),
  colocated otherwise (the user, 2026-12-02; until then direct), which is
  direct for any mutex registered without storage.
"""

from __future__ import annotations

import csv
import functools
import glob
import os
import tomllib

FENCE_CHECK_FILE = "inventory/fence_check.toml"
FACTS_GLOB = "inventory/facts/*.csv"
SHIM_STATS_SUFFIX = ".shim.txt"

# Threads beyond the workers that may hold a lock id at the same time.
EXTRA_THREADS = 2

# MUTEX_SHIM_SITE_PATH values, and the locks the shim can build inside a
# pthread_mutex_t (inline_kind_for in preload/pthread_lock_shim.cpp; keep the
# two in step). On glibc x86-64 the mutex leaves 32 bytes after the shim's
# header: these three fit and allocate nothing in init().
SITE_PATHS = ("auto", "inline", "direct", "colocated", "wrapper")
DEFAULT_SITE_PATH = "auto"
INLINE_LOCKS = frozenset({"spin", "hard_spin", "exp_spin"})
SITE_PATH_SEPARATOR = "@"


def split_lock(name: str) -> tuple[str, str | None]:
    """``exp_spin@wrapper`` -> (``exp_spin``, ``wrapper``); a bare name -> (name, None)."""
    base, sep, path = name.partition(SITE_PATH_SEPARATOR)
    return base, (path if sep else None)


def base_lock(name: str) -> str:
    """The library lock a selection entry runs (its name without a site path)."""
    return split_lock(name)[0]


def site_path(name: str) -> str:
    """The site path a selection entry asks the shim for (``auto`` when it names none)."""
    return split_lock(name)[1] or DEFAULT_SITE_PATH


def resolved_site_path(name: str) -> str:
    """The path the shim takes for this entry: what ``auto`` becomes, or the one named.

    ``colocated`` is what the record latches take when Tigon allocates the
    storage (patch 0004); the shim's other mutexes, without storage, go direct.
    """
    base, path = split_lock(name)
    path = path or DEFAULT_SITE_PATH
    if path == "auto":
        return "inline" if base in INLINE_LOCKS else "colocated"
    return path


def site_path_error(name: str) -> str | None:
    """Why a selection entry's site path is invalid, or None."""
    base, path = split_lock(name)
    if path is None:
        return None
    if path not in SITE_PATHS:
        return f"{name!r} names site path {path!r}; choose from {', '.join(SITE_PATHS)}"
    if path == "inline" and base not in INLINE_LOCKS:
        return (f"{name!r}: {base} cannot live inside a pthread_mutex_t; inline locks are "
                f"{', '.join(sorted(INLINE_LOCKS))}")
    return None


def max_threads(threads: int) -> int:
    """MUTEX_SHIM_MAX_THREADS for a Tigon run with this many workers."""
    return threads + EXTRA_THREADS


@functools.lru_cache(maxsize=None)
def _fence_checks(path: str = FENCE_CHECK_FILE) -> tuple[dict, ...]:
    try:
        with open(path, "rb") as handle:
            data = tomllib.load(handle)
    except OSError:
        return ()
    return tuple(data.get("checks", ()))


def fence_check(lock: str) -> dict | None:
    """The newest fence-free check that ran ``lock``: platform, date, result."""
    lock = base_lock(lock)
    newest = None
    for check in _fence_checks():
        for result in ("passed", "missing_fences", "hangs", "controls"):
            if lock in check.get(result, ()):
                if newest is None or check.get("date", "") >= newest["date"]:
                    newest = {"platform": check.get("platform"), "date": check.get("date", ""), "result": result}
    return newest


def fence_verified(lock: str) -> bool:
    check = fence_check(lock)
    return check is not None and check["result"] == "passed"


def shim_fence(lock: str, policy: str) -> bool:
    """Whether the shim fences around ``lock``: policy auto, on or off."""
    if policy == "on":
        return True
    if policy == "off":
        return False
    return not fence_verified(lock)


def _names(field: str) -> list[str]:
    return [item.strip() for item in (field or "").split(",") if item.strip()]


@functools.lru_cache(maxsize=None)
def _instance_state(pattern: str = FACTS_GLOB) -> dict[str, dict[str, list[str]]]:
    """Per lock, the state every instance shares, from the inventory facts of any platform.

    "static": class-level statics (a function-local static such as exp_spin's
    back-off counter is shared too, but does not make the instances one lock);
    "thread_local": per-thread state, one copy for all of a thread's instances.
    """
    state: dict[str, dict[str, set]] = {}
    for path in sorted(glob.glob(pattern)):
        try:
            with open(path, encoding="utf-8") as handle:
                rows = list(csv.DictReader(line for line in handle if not line.startswith("#")))
        except OSError:
            continue
        for row in rows:
            static = [name for name in _names(row.get("static_data")) if "()::" not in name]
            local = _names(row.get("thread_local"))
            if static or local:
                entry = state.setdefault(row["name"], {"static": set(), "thread_local": set()})
                entry["static"].update(static)
                entry["thread_local"].update(local)
    return {name: {key: sorted(values) for key, values in entry.items()} for name, entry in state.items()}


# The counting-network locks (BitonicCountingLock and PeriodicCountingLock)
# hang intermittently at the B+-tree site: about 1 run in 5 of the
# 2026-11-29 stress test (8 threads, inserts then deletes), with every waiter
# inside the lock waiting for its grant. Only when threads wait for a writer
# by taking and releasing the node's lock: with that wait removed, 16 of 16
# runs passed; every other lock family passes with it. Under investigation
# (LOCK_PERFORMANCE_PLAN.md, Findings).
BTREE_SITE_HANGS = frozenset(
    f"{network}_{balancer}"
    for network in ("bitonic", "periodic")
    for balancer in ("cas", "bl", "lamport", "bakery", "elevator")
)


def tigon_unusable(lock: str, sites) -> str | None:
    """Why ``lock`` cannot be injected at these Tigon sites, or None if it can.

    Tigon needs many independent instances: one latch per record, one per
    B+-tree node, and the B+-tree holds two node latches at once. Any state
    shared by all instances rules a lock out. Per-thread state would be
    enough for some locks used one at a time (cohortMCS, ring_ticket), but
    not for others (hopscotch_local, retired since, hung at the latch site,
    which is never nested), and the facts cannot tell them apart.
    """
    if not sites or list(sites) == ["none"]:
        return None
    lock = base_lock(lock)
    if lock in BTREE_SITE_HANGS and "btree" in sites:
        return ("it hangs intermittently at the B+-tree site (the counting-network locks, "
                "2026-11-29 stress test; under investigation)")
    state = _instance_state().get(lock)
    if state is None:
        return None
    if state["static"]:
        return (f"its state is class-level ({', '.join(state['static'])}): every instance is the "
                "same lock, so all of Tigon's latches would be one lock")
    if state["thread_local"]:
        return (f"its per-thread state ({', '.join(state['thread_local'])}) is shared by every "
                "instance, so a thread's latches interfere with each other")
    return None


def stats_path(logs_folder: str, data_file_name: str) -> str:
    """Where the shim writes one point's counters: <logs>/<csv stem>.shim.txt."""
    stem = os.path.splitext(os.path.basename(data_file_name))[0]
    return os.path.join(logs_folder, stem + SHIM_STATS_SUFFIX)


def _number(text: str):
    try:
        return int(text)
    except ValueError:
        return text


def parse_stats(text: str) -> dict:
    """The shim's key=value counters; ``site.<name>.<counter>`` lines go under "sites"."""
    stats: dict = {}
    sites: dict = {}
    for line in text.splitlines():
        key, sep, value = line.strip().partition("=")
        if not sep:
            continue
        if key.startswith("site."):
            _, _, rest = key.partition(".")
            site, _, counter = rest.rpartition(".")
            if site and counter:
                sites.setdefault(site, {})[counter] = _number(value)
            continue
        stats[key] = _number(value)
    if sites:
        stats["sites"] = sites
    return stats


def collect_stats(logs_folder: str) -> dict:
    """Every point's shim counters in a run's logs folder, by CSV file name."""
    collected = {}
    try:
        names = sorted(os.listdir(logs_folder))
    except OSError:
        return collected
    for name in names:
        if not name.endswith(SHIM_STATS_SUFFIX):
            continue
        try:
            with open(os.path.join(logs_folder, name), encoding="utf-8") as handle:
                collected[name[: -len(SHIM_STATS_SUFFIX)] + ".csv"] = parse_stats(handle.read())
        except OSError:
            continue
    return collected
