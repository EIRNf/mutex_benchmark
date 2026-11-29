#!/bin/sh
# fence_check.sh — the fence-free correctness check (LOCK_PERFORMANCE_PLAN.md,
# Phases 2 and 3): each lock, in lock-level and thread-level mode, at 2, 4 and
# 8 threads, 5 runs of 0.3 s each, with no fences of the benchmark's around the
# critical section. A run fails when the shared counter loses updates (the
# benchmark exits non-zero) and hangs when it outlives 30 s. Lock-level mode
# is the oracle: it catches missing acquire and release fences that
# thread-level mode rarely shows. On x86 only write-then-read bugs can show.
#
# usage: scripts/fence_check.sh [-b builddir] [lock ...]     (default: every registered lock)
#
# One line per lock, mode and thread count: "<lock> <mode> t=<n> fail=<k> hang=<k>".
# The control unfenced_ticket must fail in lock-level mode; if it does not, the
# check proves nothing on this machine. Record the results as a [[checks]]
# entry in inventory/fence_check.toml.
set -u

builddir=build
if [ "${1:-}" = "-b" ]; then builddir=$2; shift 2; fi
bench="$builddir/apps/max_contention_bench/max_contention_bench"
if [ ! -x "$bench" ]; then
    echo "error: $bench not found; build first (meson compile -C $builddir)" >&2
    exit 1
fi
if [ $# -eq 0 ]; then
    probe="$builddir/apps/lock_inventory/lock_inventory"
    if [ ! -x "$probe" ]; then
        echo "error: no locks given and $probe not built (ninja -C $builddir apps/lock_inventory/lock_inventory)" >&2
        exit 1
    fi
    # The probe's CSV: two header lines, then one row per lock and thread count.
    set -- $("$probe" | awk -F, 'NR > 2 && !seen[$1]++ { print $1 }')
fi

for lock in "$@"; do
    for mode in lock-level thread-level; do
        flag=""
        [ "$mode" = thread-level ] && flag=--thread-level
        for t in 2 4 8; do
            fail=0; hang=0
            for r in 1 2 3 4 5; do
                # perl's alarm: a portable timeout (macOS has no timeout(1)).
                perl -e 'alarm 30; exec @ARGV' "$bench" "$lock" "$t" 0.3 --no-output $flag >/dev/null 2>&1
                rc=$?
                if [ $rc -eq 142 ]; then hang=$((hang + 1)); elif [ $rc -ne 0 ]; then fail=$((fail + 1)); fi
            done
            echo "$lock $mode t=$t fail=$fail hang=$hang"
        done
    done
done
