#!/bin/sh
# hub --heartbeat-fd N (no hardware; SIMULATED pump):
#  1. the first heartbeat line comes only once the hub is ready: hub.sock exists the moment it
#     is read
#  2. at least 2 more lines in the 2.5 s after the first (one a second), every line
#     "hub pid=<hub's pid> received=N rejected=N records=N syncs=N max_sync_us=N phase=NAME"
#  3. without the flag nothing is written to fd 3; -d DIR and -t work as before (socket in DIR,
#     the TEST TIMINGS line with -t)
#  4. bad values exit 1 (EXIT_USAGE): fd 2, fd not open, not a number, missing; so does an
#     unknown option, as before
set -eu
BIN=${BIN:?BIN not set}
RUNNER=${RUNNER:-}
root=$(mktemp -d "${TMPDIR:-/tmp}/plant-hubhb-XXXXXX")
hub=""; reader=""
cleanup() { for p in $hub $reader; do kill -9 "$p" 2>/dev/null || true; done; rm -rf "$root"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; for f in "$root"/*.err "$root/hb.txt"; do [ -f "$f" ] && { echo "--- $f"; tail -n 20 "$f"; }; done; exit 1; }
wait_until() { n=$(( $1 * 20 )); shift; while ! eval "$1"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.05; done; }
lines() { wc -l <"$root/hb.txt" | tr -d ' '; }

d="$root/d 1"; mkdir -p "$d"
mkfifo "$root/hb.fifo"
# Reader: as soon as the first line arrives, note whether hub.sock already exists.
{
    IFS= read -r first
    if [ -S "$d/hub.sock" ]; then echo yes; else echo no; fi >"$root/sock_at_first"
    printf '%s\n' "$first"
    cat
} <"$root/hb.fifo" >"$root/hb.txt" &
reader=$!
$RUNNER "$BIN/hub" -d "$d" --heartbeat-fd 3 3>"$root/hb.fifo" 2>"$root/hub.err" &
hub=$!
wait_until 10 '[ -s "$root/sock_at_first" ]' || fail "no heartbeat line within 10 s"
[ "$(cat "$root/sock_at_first")" = yes ] || fail "first heartbeat came before hub.sock existed"
echo "1. first heartbeat only after hub.sock was bound: PASS"

sleep 2.5
n=$(lines)
[ "$n" -ge 3 ] || fail "$n heartbeat line(s) in the 2.5 s after the first (want the first + at least 2)"
bad=$(grep -Evc "^hub pid=$hub received=[0-9]+ rejected=[0-9]+ records=[0-9]+ syncs=[0-9]+ max_sync_us=[0-9]+ phase=[A-Za-z_]+\$" "$root/hb.txt" || true)
[ "$bad" -eq 0 ] || fail "$bad heartbeat line(s) not in the expected format"
grep -q ' phase=none$' "$root/hb.txt" && fail "phase=none while the engine is running"
kill -TERM "$hub"
rc=0; wait "$hub" || rc=$?; hub=""
[ "$rc" -eq 0 ] || fail "hub exited $rc on SIGTERM"
wait "$reader" 2>/dev/null || true; reader=""
echo "2. $n lines, one a second, e.g. \"$(head -n 1 "$root/hb.txt")\": PASS"

d2="$root/d 2"; mkdir -p "$d2"
: >"$root/fd3.txt"
$RUNNER "$BIN/hub" -t -d "$d2" 3>"$root/fd3.txt" 2>"$root/hub2.err" &
hub=$!
wait_until 10 '[ -S "$d2/hub.sock" ]' || fail "hub -t -d DIR: no socket in DIR"
grep -q "water: TEST TIMINGS (-t)" "$root/hub2.err" || fail "hub -t: no TEST TIMINGS line"
sleep 1.5
[ ! -s "$root/fd3.txt" ] || fail "hub without --heartbeat-fd wrote to fd 3"
kill -TERM "$hub"
rc=0; wait "$hub" || rc=$?; hub=""
[ "$rc" -eq 0 ] || fail "hub -t exited $rc on SIGTERM"
echo "3. no flag: nothing on fd 3; -d DIR and -t as before: PASS"

d3="$root/d3"; mkdir -p "$d3"
usage() { rc=0; "$BIN/hub" -d "$d3" "$@" 2>>"$root/usage.err" || rc=$?; [ "$rc" -eq 1 ] || fail "hub $* exited $rc, expected 1"; }
usage --heartbeat-fd 2
usage --heartbeat-fd 9
usage --heartbeat-fd x3
usage --heartbeat-fd
usage -x
[ ! -e "$d3/hub.sock" ] || fail "a hub with bad arguments created its socket"
echo "4. bad --heartbeat-fd values and unknown options exit 1: PASS"
echo "it_hub_heartbeat: PASS"
