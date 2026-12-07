#!/bin/sh
# sampler --heartbeat-fd N, fed by tests/fakeuno through a FIFO (synthetic values, no hardware):
#  1. before the first frame (fakeuno held back 2.5 s, as while the Uno boots): at least 2 lines
#     with frames_ok=0, since_valid_ms rising; every line
#     "sampler pid=<pid> frames_ok=N bad_frames=N sent=N send_drops=N since_valid_ms=N"
#  2. fakeuno running: frames_ok and sent rise, since_valid_ms stays under 1000
#  3. a garbage line: bad_frames=1
#  4. hub stopped: the sampler keeps running and beating, send_drops keeps rising, no exit; a new
#     hub (as the supervisor would restart it): sent rises again
#  5. without the flag nothing is written to fd 4; -p prints readings as before
#  6. bad --heartbeat-fd values and unknown options exit 1 (EXIT_USAGE)
set -eu
BIN=${BIN:?BIN not set}
RUNNER=${RUNNER:-}
root=$(mktemp -d "${TMPDIR:-/tmp}/plant-samphb-XXXXXX")
pids=""
cleanup() { exec 3>&- 2>/dev/null || true; for p in $pids; do kill -9 "$p" 2>/dev/null || true; done; rm -rf "$root"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; for f in "$root"/*.err "$root/hb.txt"; do [ -f "$f" ] && { echo "--- $f"; tail -n 15 "$f"; }; done; exit 1; }
wait_until() { n=$(( $1 * 20 )); shift; while ! eval "$1"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.05; done; }
alive() { kill -0 "$1" 2>/dev/null; }
hb="$root/hb.txt"
lines() { wc -l <"$hb" | tr -d ' '; }
# value of field $1 in the last heartbeat line
last() { tail -n 1 "$hb" | sed -n "s/.* $1=\([0-9]*\).*/\1/p"; }
start_hub() { $RUNNER "$BIN/hub" -d "$d" 2>>"$root/hub.err" & hub=$!; pids="$pids $hub"; wait_until 10 '[ -S "$d/hub.sock" ]' || fail "hub did not start"; }

d="$root/d"; mkdir -p "$d"
mkfifo "$d/uno"
exec 3<>"$d/uno" # hold the FIFO open so the sampler never sees EOF
start_hub
$RUNNER "$BIN/sampler" -D "$d/uno" -d "$d" --heartbeat-fd 4 4>"$hb" 2>"$root/sampler.err" 3>&- &
sp=$!; pids="$pids $sp"
wait_until 10 '[ "$(lines)" -ge 1 ]' || fail "no heartbeat line within 10 s"
sleep 2.5
n=$(grep -c ' frames_ok=0 ' "$hb" || true)
[ "$n" -ge 2 ] || fail "$n line(s) with frames_ok=0 while waiting for the first frame (want >= 2)"
sed -n 's/.* frames_ok=0 .* since_valid_ms=\([0-9]*\)$/\1/p' "$hb" |
    awk 'NR > 1 && $1 <= prev { exit 1 } { prev = $1 }' || fail "since_valid_ms not rising before the first frame"
bad=$(grep -Evc "^sampler pid=$sp frames_ok=[0-9]+ bad_frames=[0-9]+ sent=[0-9]+ send_drops=[0-9]+ since_valid_ms=[0-9]+\$" "$hb" || true)
[ "$bad" -eq 0 ] || fail "$bad heartbeat line(s) not in the expected format"
echo "1. $n lines with frames_ok=0 while no frame came, since_valid_ms rising: PASS"

"$BIN/fakeuno" "$d/uno" "$d/pump.sim" 2>"$root/fake.err" 3>&- &
fk=$!; pids="$pids $fk"
wait_until 10 '[ "$(last frames_ok)" -ge 5 ]' || fail "frames_ok did not reach 5 with fakeuno running"
s1=$(last sent)
wait_until 5 '[ "$(last sent)" -gt "$s1" ]' || fail "sent not rising with the hub up"
[ "$(last since_valid_ms)" -lt 1000 ] || fail "since_valid_ms $(last since_valid_ms) with frames every 200 ms"
echo "2. frames_ok=$(last frames_ok) sent=$(last sent) since_valid_ms=$(last since_valid_ms): PASS"

printf 'garbage\r\n' >&3
wait_until 5 '[ "$(last bad_frames)" -ge 1 ]' || fail "bad_frames did not count a garbage line"
[ "$(last bad_frames)" -eq 1 ] || fail "bad_frames=$(last bad_frames) after one garbage line"
echo "3. one garbage line: bad_frames=1: PASS"

kill -TERM "$hub"; wait "$hub" 2>/dev/null || true
n0=$(lines)
wait_until 5 '[ "$(last send_drops)" -gt 0 ]' || fail "send_drops not counted with the hub gone"
d1=$(last send_drops)
sleep 2.5
alive "$sp" || fail "sampler exited while the hub was gone"
grep -q "sampler: exit" "$root/sampler.err" && fail "sampler logged an exit while the hub was gone"
[ "$(lines)" -ge $((n0 + 2)) ] || fail "sampler stopped beating while the hub was gone"
d2=$(last send_drops)
[ "$d2" -gt "$d1" ] || fail "send_drops not rising with the hub gone ($d1, then $d2)"
s2=$(last sent)
start_hub
wait_until 5 '[ "$(last sent)" -gt "$s2" ]' || fail "sent not rising again after the hub came back"
echo "4. hub gone: sampler up and beating, send_drops $d1 -> $d2; new hub: sent rising again: PASS"

kill -TERM "$fk" "$sp"
rc=0; wait "$sp" || rc=$?
[ "$rc" -eq 0 ] || fail "sampler exited $rc on SIGTERM"
wait "$fk" 2>/dev/null || true

: >"$root/fd4.txt"
$RUNNER "$BIN/sampler" -p -D "$d/uno" -d "$d" 4>"$root/fd4.txt" >"$root/p.out" 2>"$root/sampler2.err" 3>&- &
sp=$!; pids="$pids $sp"
"$BIN/fakeuno" "$d/uno" "$d/pump.sim" 2>"$root/fake2.err" 3>&- &
fk=$!; pids="$pids $fk"
wait_until 10 'grep -q "^soil_raw=" "$root/p.out"' || fail "sampler -p printed no readings"
sleep 1.2
[ ! -s "$root/fd4.txt" ] || fail "sampler without --heartbeat-fd wrote to fd 4"
kill -TERM "$fk" "$sp"
rc=0; wait "$sp" || rc=$?
[ "$rc" -eq 0 ] || fail "sampler -p exited $rc on SIGTERM"
wait "$fk" 2>/dev/null || true
echo "5. no flag: nothing on fd 4; -p, -D and -d as before: PASS"

usage() { rc=0; "$BIN/sampler" -D "$d/uno" -d "$d" "$@" 2>>"$root/usage.err" 3>&- || rc=$?; [ "$rc" -eq 1 ] || fail "sampler $* exited $rc, expected 1"; }
usage --heartbeat-fd 2
usage --heartbeat-fd 9
usage --heartbeat-fd x4
usage --heartbeat-fd
usage -x
echo "6. bad --heartbeat-fd values and unknown options exit 1: PASS"
echo "it_sampler_heartbeat: PASS"
