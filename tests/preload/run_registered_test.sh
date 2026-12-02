#!/bin/sh
# run_registered_test.sh <shim_path> <victim_path> <lock_name> <site_path> <expected_path>
#
# Runs registered_sites_victim under the shim with MUTEX_SHIM_SCOPE=registered
# and MUTEX_SHIM_SITE_PATH=<site_path>, then checks the victim's own
# correctness checks and that the shim took the expected path: every record
# the victim registers (2048 at start, 512 per producer thread while it runs)
# claimed through <expected_path>, plus the one recursive mutex through the
# wrapper, and nothing claimed on first use.
set -eu

shim="$1"
victim="$2"
lock="$3"
path="$4"
expected="$5"

stats="${TMPDIR:-/tmp}/mutex_shim_registered.$$"
trap 'rm -f "$stats"' EXIT

threads=4
iters=20000
records=$((2048 + (threads / 2) * 512))

MUTEX_SHIM_LOCK="$lock" ; export MUTEX_SHIM_LOCK
MUTEX_SHIM_SCOPE=registered ; export MUTEX_SHIM_SCOPE
MUTEX_SHIM_SITE_PATH="$path" ; export MUTEX_SHIM_SITE_PATH
MUTEX_SHIM_STATS=1 ; export MUTEX_SHIM_STATS
MUTEX_SHIM_STATS_FILE="$stats" ; export MUTEX_SHIM_STATS_FILE
MUTEX_SHIM_FENCE=0 ; export MUTEX_SHIM_FENCE
MUTEX_SHIM_MAX_THREADS=$((threads + 2)) ; export MUTEX_SHIM_MAX_THREADS

case "$(uname)" in
  Darwin) DYLD_INSERT_LIBRARIES="$shim" ; export DYLD_INSERT_LIBRARIES ;;
  *)      LD_PRELOAD="$shim" ; export LD_PRELOAD ;;
esac

# The wrapper needs the target's own barrier between holding one mutex and
# trying another (the victim's "bare" phase removes it); direct and inline
# must not.
bare=bare
[ "$expected" = wrapper ] && bare=""

if ! "$victim" "$threads" "$iters" $bare; then
    echo "FAIL: victim reported errors under lock=$lock site_path=$path" >&2
    [ -f "$stats" ] && cat "$stats" >&2
    exit 1
fi
unset LD_PRELOAD DYLD_INSERT_LIBRARIES

value() { sed -n "s/^$1=//p" "$stats"; }

fail() {
    echo "FAIL: $1 (lock=$lock site_path=$path)" >&2
    cat "$stats" >&2
    exit 1
}

[ -s "$stats" ] || fail "no stats dump"
[ "$(value site_path)" = "$expected" ] || fail "site_path is '$(value site_path)', expected $expected"
[ "$(value claimed_on_first_use)" = 0 ] || fail "mutexes claimed on first use in registered scope"
# The 1000 re-registrations of the reinit phase count too.
taken=$(value "registered_$expected")
if [ "$expected" = wrapper ]; then
    [ "${taken:-0}" -ge $((records + 1000 + 1)) ] || fail "registered_wrapper=$taken"
else
    [ "${taken:-0}" -ge $((records + 1000)) ] || fail "registered_$expected=$taken, expected >= $((records + 1000))"
    [ "$(value registered_wrapper)" = 1 ] || fail "the recursive mutex did not go through the wrapper"
fi

echo "REGISTERED TEST OK lock=$lock site_path=$path -> $expected registered=$taken max_rss_kb=$(value max_rss_kb)"
