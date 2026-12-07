#!/bin/sh
# The hub and pumpd as separate REAL processes (decisions B1-B4): fake Uno -> sampler -> hub (-t) ->
# pumpd --sim (SIMULATED relay file). No supervisor, no hardware.
#  1. pumpd absent when the hub starts: PUMP_UNAVAILABLE (0x100) blocks watering, nothing is
#     requested however dry; pumpd starts -> the hub connects within ~1 s, the block clears, one
#     watering runs, WATER_END is logged before the DIAG, and only pumpd wrote the relay.
#  2. hub frozen (SIGSTOP) mid-dose: pumpd ends the dose on its own (DOSE_DONE, ~3 s), relay OFF
#     while the hub is still frozen; resumed, the hub logs pumpd's WATER_END.
#  3. pumpd killed (kill -9) mid-dose: the relay stays latched ON (known: only the supervisor's
#     restart and fail-OFF wiring cover it); the hub sees the link drop and locks out ACTUATOR. A
#     new pumpd switches the relay OFF first, and the hub reconnects to it by itself.
set -eu
BIN=${BIN:?BIN not set}
RUNNER=${RUNNER:-}
root=$(mktemp -d "${TMPDIR:-/tmp}/plant-it-XXXXXX")
pids=""
cleanup() { for p in $pids; do kill -CONT "$p" 2>/dev/null || true; kill -9 "$p" 2>/dev/null || true; done; rm -rf "$root"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; for f in "$d"/*.err; do echo "--- $f"; tail -n 20 "$f"; done; exit 1; }
log()   { "$BIN/plantctl" -d "$d" tail 1000000 2>/dev/null; }
count() { log | grep -c "$1" || true; }
relay() { cat "$d/pump.sim" 2>/dev/null || echo "?"; }
wait_until() {
    n=$(( $1 * 10 )); shift
    while ! eval "$1"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.1; done
}
start_pumpd() {
    rm -f "$d/pumpd.sock"   # a pumpd killed with -9 leaves it; this test waits for the new one
    $RUNNER "$BIN/pumpd" --sim -d "$d" 2>>"$d/pumpd.err" &
    pumpd_pid=$!; pids="$pids $pumpd_pid"
    wait_until 10 '[ -S "$d/pumpd.sock" ]' || fail "pumpd did not start"
}
links_up() { grep -c 'pumpd link UP' "$d/hub.err" || true; }
# setup <name>: hub, sampler and fake Uno (dry soil, so the engine wants water); no pumpd yet.
setup() {
    d="$root/$1"; mkdir -p "$d"; : > "$d/hub.err"
    $RUNNER "$BIN/hub" -d "$d" -t 2>>"$d/hub.err" &
    hub_pid=$!; pids="$pids $hub_pid"
    wait_until 20 'grep -q "water: replayed" "$d/hub.err"' || fail "hub did not start"
    mkfifo "$d/uno"
    exec 3<>"$d/uno"
    $RUNNER "$BIN/sampler" -D "$d/uno" -d "$d" 2>"$d/sampler.err" 3>&- &
    pids="$pids $!"
    "$BIN/fakeuno" "$d/uno" "$d/pump.sim" 8 2>"$d/fake.err" 3>&- &
    pids="$pids $!"
}

# ---------------------------------------------------------------- 1. pumpd absent, then started
setup absent
wait_until 20 'log | grep -q "PHASE DRY_DWELL"' || fail "soil never read dry"
sleep 8 # past warm-up (3 s) and dwell (3 s): would have watered by now
[ "$(count WATER_INTENT)" -eq 0 ] || fail "watered with no pumpd"
b=$(log | awk '$6 == "BLOCKS" { b = $7 } END { print b }')
[ "$b" = 0x100 ] || fail "last BLOCKS $b, want 0x100 PUMP_UNAVAILABLE only"
"$BIN/plantctl" -d "$d" status | grep -q '^blocks: *0x100 PUMP_UNAVAILABLE' || fail "plantctl does not name the block"
grep -q 'pumpd not available' "$d/hub.err" || fail "hub did not log that pumpd is missing"
[ "$(grep -c 'pumpd not available' "$d/hub.err")" -eq 1 ] || fail "the retry is logged on every attempt"
t0=$(date +%s%N)
start_pumpd
wait_until 3 '[ "$(links_up)" -eq 1 ]' || fail "hub did not connect to pumpd"
up_ms=$(( ($(date +%s%N) - t0) / 1000000 ))
wait_until 20 '[ "$(count "DIAG ")" -ge 1 ]' || fail "no watering after pumpd started"
log | grep -q 'DIAG OK' || { log | grep 'DIAG '; fail "diagnosis not OK"; }
[ "$(count WATER_INTENT)" -eq 1 ] || fail "want exactly one watering"
end_seq=$(log | awk '/WATER_END/ { print $1; exit }'); diag_seq=$(log | awk '/DIAG / { print $1; exit }')
[ -n "$end_seq" ] && [ "$end_seq" -lt "$diag_seq" ] || fail "WATER_END (seq $end_seq) not logged before the DIAG (seq $diag_seq)"
writers=$(awk '{ print $2 }' "$d/pump.sim.log" | sort -u | tr '\n' ' ')
[ "$writers" = "$pumpd_pid " ] || fail "relay written by '$writers', want only pumpd $pumpd_pid"
"$BIN/plantctl" -d "$d" status | grep -q '^last water: dose 3000 ms .*, ran [0-9]* ms (DOSE_DONE), result DIAG OK' \
    || { "$BIN/plantctl" -d "$d" status; fail "plantctl status does not show the runtime"; }
echo "1. no pumpd: BLOCKS 0x100, no watering; pumpd started: link up in ${up_ms} ms, $(log | grep -o 'WATER_END ran=[0-9]*ms DOSE_DONE'), DIAG OK, only pumpd wrote the relay: PASS"
exec 3>&-

# ---------------------------------------------------------------- 2. hub frozen mid-dose
setup frozen
start_pumpd
wait_until 30 '[ "$(relay)" = 1 ]' || fail "relay never switched on"
kill -STOP "$hub_pid"
wait_until 5 '[ "$(relay)" = 0 ]' || fail "relay still ON 5 s after the hub froze"
on_ms=$(awk '$3 == "ON" { on = $1 } $3 == "OFF" && on { off = $1 } END { print int((off - on) / 1000000) }' "$d/pump.sim.log")
grep -q 'run ended (DOSE_DONE)' "$d/pumpd.err" || fail "pumpd did not end the dose itself"
sleep 1
kill -CONT "$hub_pid"
wait_until 10 '[ "$(count WATER_END)" -eq 1 ]' || fail "hub did not log WATER_END after resuming"
echo "2. hub frozen mid-dose: pumpd ended the dose on its own (relay ON ${on_ms} ms), hub logged $(log | grep -o 'WATER_END ran=[0-9]*ms [A-Z_]*') after resuming: PASS"
exec 3>&-

# ---------------------------------------------------------------- 3. pumpd killed mid-dose
setup killed
start_pumpd
wait_until 30 '[ "$(relay)" = 1 ]' || fail "relay never switched on"
kill -9 "$pumpd_pid"
wait_until 5 '[ "$(count "LOCKOUT ACTUATOR")" -eq 1 ]' || fail "no ACTUATOR lockout after pumpd died mid-run"
grep -q 'pumpd link DOWN' "$d/hub.err" || fail "hub did not log the drop"
[ "$(relay)" = 1 ] || fail "relay changed with pumpd dead (nobody should have written it)"
[ "$(count WATER_END)" -eq 0 ] || fail "WATER_END logged for a run nobody measured"
old=$pumpd_pid
start_pumpd
wait_until 3 '[ "$(relay)" = 0 ]' || fail "new pumpd did not switch the relay OFF"
[ "$(awk 'END { print $2 " " $3 }' "$d/pump.sim.log")" = "$pumpd_pid OFF" ] || fail "OFF not by the new pumpd"
wait_until 3 '[ "$(links_up)" -eq 2 ]' || fail "hub did not reconnect to the new pumpd"
"$BIN/plantctl" -d "$d" status | grep -q '^lockout: *ACTUATOR' || fail "lockout gone after the reconnect"
echo "3. pumpd $old killed mid-dose: relay latched ON (as documented), hub LOCKOUT ACTUATOR, no WATER_END; new pumpd $pumpd_pid OFF first, hub reconnected, still locked out: PASS"

kill -TERM "$hub_pid"; wait "$hub_pid" || fail "hub exit status"
grep 'hub: exit' "$d/hub.err" | sed 's/^/   /'
echo "it_hub_pumpd: PASS"
