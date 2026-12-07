#!/bin/sh
# Stale detection through the REAL processes (DESIGN §6 #4: a sensor fault LOGGED in under 5 s).
# fake Uno -> FIFO -> sampler -> hub (-t) -> plant.plog -> plantctl. Simulated only, no hardware.
#  1. Once the hub is healthy (blocks 0x00), the fake Uno is frozen (SIGSTOP): no more readings.
#     The hub must append BLOCKS with SOIL_STALE|LEVEL_STALE within [4.5 s, 5.0 s) of the last
#     sample in the log: woken by the engine's deadline (stale_ms 4500), not by the 1 s poll.
#  2. While nothing arrives, the hub must not spin: under 0.2 s of CPU in 10 s of silence.
#  3. Readings come back: the stale blocks clear again.
set -eu
BIN=${BIN:?BIN not set}
RUNNER=${RUNNER:-}
root=$(mktemp -d "${TMPDIR:-/tmp}/plant-it-XXXXXX")
pids=""
cleanup() { for p in $pids; do kill -CONT "$p" 2>/dev/null || true; kill -9 "$p" 2>/dev/null || true; done; rm -rf "$root"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; for f in "$d"/*.err; do echo "--- $f"; tail -n 20 "$f"; done; exit 1; }
log() { "$BIN/plantctl" -d "$d" tail 1000000 2>/dev/null; }
wait_until() {
    n=$(( $1 * 10 )); shift
    while ! eval "$1"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.1; done
}
blocks_now() { log | awk '$5=="system" && $6=="BLOCKS"{b=$7} END{print b}'; }
# stale_after SEQ: ms from the last sample to the first BLOCKS after seq SEQ with SOIL_STALE and
# LEVEL_STALE (bits 0 and 1: low hex digit 3, 7, b or f). Empty if there is none yet.
stale_after() {
    log | awk -v sb="$1" '$5=="soil" || $5=="level" {last=$4}
        $5=="system" && $6=="BLOCKS" && $1+0 > sb+0 && $7 ~ /[37bf]$/ {printf "%d", ($4 - last) * 1000 + 0.5; exit}'
}
cpu_ticks() { awk '{print $14 + $15}' "/proc/$1/stat"; }

d="$root/stale"; mkdir -p "$d"; : > "$d/hub.err"
$RUNNER "$BIN/pumpd" --sim -d "$d" 2>>"$d/pumpd.err" &   # else PUMP_UNAVAILABLE (0x100) stays set
pids="$pids $!"
wait_until 10 '[ -S "$d/pumpd.sock" ]' || fail "pumpd did not start"
$RUNNER "$BIN/hub" -d "$d" -t 2>>"$d/hub.err" &
hub_pid=$!; pids="$pids $hub_pid"
wait_until 20 'grep -q "water: replayed" "$d/hub.err"' || fail "hub did not start"
mkfifo "$d/uno"
exec 3<>"$d/uno"   # hold the FIFO open: the sampler never sees EOF while the fake Uno is frozen
start_sampler() {
    $RUNNER "$BIN/sampler" -D "$d/uno" -d "$d" 2>>"$d/sampler.err" 3>&- &
    sampler_pid=$!; pids="$pids $sampler_pid"
}
start_sampler
"$BIN/fakeuno" "$d/uno" "$d/pump.sim" 8 2>"$d/fake.err" 3>&- &
fake_pid=$!; pids="$pids $fake_pid"

# ---------------------------------------------------------------- 1. logged in under 5 s
wait_until 30 '[ "$(blocks_now)" = 0x00 ] || [ "$(blocks_now)" = 0x40 ]' || fail "never healthy: blocks $(blocks_now)"
seq_before=$(log | tail -n 1 | awk '{print $1}')
kill -STOP "$fake_pid"
wait_until 10 '[ -n "$(stale_after "$seq_before")" ]' || fail "no stale blocks logged within 10 s: $(blocks_now)"
gap=$(stale_after "$seq_before")   # plantctl prints mono_s to the ms
echo "   last sample -> stale BLOCKS logged: ${gap} ms"
[ "$gap" -ge 4500 ] && [ "$gap" -lt 5000 ] || fail "1: stale logged ${gap} ms after the last sample (want 4500..4999)"

# ---------------------------------------------------------------- 2. no busy loop while silent
c0=$(cpu_ticks "$hub_pid"); sleep 10; c1=$(cpu_ticks "$hub_pid")
hz=$(getconf CLK_TCK)
echo "   hub CPU in 10 s of silence: $((c1 - c0)) ticks (CLK_TCK $hz)"
[ $(( (c1 - c0) * 1000 / hz )) -lt 200 ] || fail "2: hub used $(( (c1 - c0) * 1000 / hz )) ms CPU in 10 s of silence"

# ---------------------------------------------------------------- 3. readings return
kill -CONT "$fake_pid"
kill -0 "$sampler_pid" 2>/dev/null || { echo "   sampler exited during the outage (as designed); restarting it"; start_sampler; }
wait_until 20 '[ "$(blocks_now)" = 0x00 ] || [ "$(blocks_now)" = 0x40 ]' || fail "3: stale did not clear: $(blocks_now)"

kill -TERM "$hub_pid"; wait "$hub_pid" || fail "hub exit status"
grep 'hub: exit' "$d/hub.err" | sed 's/^/   /'
echo "it_stale: PASS"
