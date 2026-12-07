#!/bin/sh
# End to end through the REAL processes: fake Uno -> FIFO -> sampler -> Unix socket -> hub (store,
# watering engine) -> pumpd (pump control, the SIMULATED relay file) -> plant.plog -> plantctl.
# Short engine timings (hub -t). Everything here is simulated; no hardware is involved.
#  1. a full watering cycle ends with DIAG OK, the intent was saved before the relay went on, and
#     pumpd is the only process that wrote the relay;
#  2. a clean hub restart replays the history and does NOT water a second time;
#  3. kill -9 of the hub mid-dose: pumpd switches the relay OFF at once (the link dropped), and the
#     restarted hub locks out with UNFINISHED_WATERING;
#  4. one soil reading of exactly 0 is logged as SOIL_RAIL at once, and cleared by 5 good ones.
set -eu
BIN=${BIN:?BIN not set}
RUNNER=${RUNNER:-}
root=$(mktemp -d "${TMPDIR:-/tmp}/plant-it-XXXXXX")   # TMPDIR=/dev/shm runs it on tmpfs
pids=""
cleanup() { for p in $pids; do kill -9 "$p" 2>/dev/null || true; done; rm -rf "$root"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; for f in "$d"/*.err; do echo "--- $f"; tail -n 20 "$f"; done; exit 1; }

log()     { "$BIN/plantctl" -d "$d" tail 1000000 2>/dev/null; }
count()   { log | grep -c "$1" || true; }
relay()   { cat "$d/pump.sim" 2>/dev/null || echo "?"; }
# wait_until <seconds> <shell condition>
wait_until() {
    n=$(( $1 * 10 )); shift
    while ! eval "$1"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.1; done
}

start_hub() {
    before=$(grep -c 'water: replayed' "$d/hub.err" 2>/dev/null || true)
    $RUNNER "$BIN/hub" -d "$d" -t 2>>"$d/hub.err" &
    hub_pid=$!; pids="$pids $hub_pid"
    wait_until 20 '[ "$(grep -c "water: replayed" "$d/hub.err")" -gt "$before" ]' || fail "hub did not start"
}

start_pumpd() {
    $RUNNER "$BIN/pumpd" --sim -d "$d" 2>>"$d/pumpd.err" &
    pumpd_pid=$!; pids="$pids $pumpd_pid"
    wait_until 10 '[ -S "$d/pumpd.sock" ]' || fail "pumpd did not start"
}

# setup <name>: a fresh data dir with pumpd, a hub, the real sampler and a fake Uno.
setup() {
    d="$root/$1"; mkdir -p "$d"; : > "$d/hub.err"
    start_pumpd
    start_hub
    mkfifo "$d/uno"
    exec 3<>"$d/uno"                     # hold the FIFO open so the sampler never sees EOF
    $RUNNER "$BIN/sampler" -D "$d/uno" -d "$d" 2>"$d/sampler.err" 3>&- &
    pids="$pids $!"
    "$BIN/fakeuno" "$d/uno" "$d/pump.sim" 8 2>"$d/fake.err" 3>&- &
    pids="$pids $!"
}

# ---------------------------------------------------------------- 1. full cycle
setup cycle
wait_until 40 '[ "$(count WATER_INTENT)" -ge 1 ]' || fail "no watering requested"
wait_until 10 '[ "$(relay)" = 1 ]'                || fail "relay never switched on"
wait_until 40 '[ "$(count "DIAG ")" -ge 1 ]'       || fail "no diagnosis"
log | grep -q 'DIAG OK'                            || { log | grep 'DIAG '; fail "diagnosis was not OK"; }
[ "$(relay)" = 0 ]                                 || fail "relay still on after the watering"
# The intent was logged before the relay switched on. Compare exact nanoseconds: plantctl prints
# mono_s rounded to 1 ms, which made this fail whenever the save took under 0.5 ms (tmpfs).
# So read the intent record from plant.plog itself. record.h: record i starts at byte 32*i, with
# sensor_id at +2, flags at +3, seq (u32 LE) at +4 and mono_ns (u64 LE) at +8.
# What this shows: water.c stamps an event just before saving it (fdatasync for the intent) and
# only then passes the start to pump control, so a relay that switched on first fails here. It
# cannot show the fdatasync itself (that needs a power cut, and on tmpfs it is a no-op).
iseq=$(log | awk '/WATER_INTENT/ { print $1; exit }')
on_ns=$(awk '$3 == "ON" { print $1; exit }' "$d/pump.sim.log")
[ -n "$iseq" ] && [ -n "$on_ns" ] || fail "no WATER_INTENT in the log or no ON in pump.sim.log"
rec() { od -An -v --endian=little -t "u$2" -j $((iseq * 32 + $1)) -N "$2" "$d/plant.plog" | tr -d ' \n'; }
# Check the bytes are that record: seq matches, SENSOR_SYSTEM, flags = REC_EVENT_FLAGS(5) = 0x51.
[ "$(rec 4 4)" = "$iseq" ] && [ "$(rec 2 1)" = 0 ] && [ "$(rec 3 1)" = 81 ] \
    || fail "plant.plog record $iseq is not the WATER_INTENT (seq $(rec 4 4), sensor $(rec 2 1), flags $(rec 3 1))"
intent_ns=$(rec 8 8)
[ "$intent_ns" -lt "$on_ns" ] || fail "relay ON at $on_ns ns, not after the intent at $intent_ns ns"
writers=$(awk '{ print $2 }' "$d/pump.sim.log" | sort -u | tr '\n' ' ')
[ "$writers" = "$pumpd_pid " ] || fail "relay written by pids '$writers', want only pumpd $pumpd_pid"
log | grep -q 'WATER_END ran=[0-9]*ms DOSE_DONE' || { log | grep WATER_END; fail "no WATER_END DOSE_DONE logged"; }
echo "1. full cycle: PASS ($(count WATER_INTENT) intent, DIAG OK, intent logged $(( (on_ns - intent_ns) / 1000 )) us before relay ON, only pumpd wrote the relay, $(log | grep -o 'WATER_END ran=[0-9]*ms DOSE_DONE'))"

# ---------------------------------------------------------------- 2. clean restart
kill -TERM "$hub_pid"
set +e; wait "$hub_pid"; hrc=$?; set -e
[ $hrc -eq 0 ] || fail "hub exit $hrc on SIGTERM"
start_hub
wait_until 30 '[ "$(count "PHASE DRY_DWELL")" -ge 2 ]' \
    || fail "after the restart the soil never read dry again (test would prove nothing)"
sleep 10                                           # long past warm-up + dwell + confirm
[ "$(count WATER_INTENT)" -eq 1 ] || fail "watered again after a restart: the history was not restored"
[ "$(count LOCKOUT)" -eq 0 ]      || fail "unexpected lockout after a clean restart"
blocks=$(log | awk '/BLOCKS/ { b = $7 } END { print b }')
[ $(( blocks & 0x40 )) -ne 0 ]    || fail "last BLOCKS $blocks lacks RATE_LIMIT (0x40)"
echo "2. clean restart: PASS (dry again, but blocked by RATE_LIMIT; still $(count WATER_INTENT) intent)"

# ---------------------------------------------------------------- 3. crash mid-dose
exec 3>&-
setup crash
wait_until 40 '[ "$(relay)" = 1 ]' || fail "relay never switched on"
kill -9 "$hub_pid"
set +e; { wait "$hub_pid"; } 2>/dev/null; set -e
# pumpd sees the link drop and switches OFF on its own, without waiting for the 5 s hub timeout.
wait_until 1 '[ "$(relay)" = 0 ]' || fail "relay still ON 1 s after the hub was killed"
last=$(tail -n 1 "$d/pump.sim.log")
[ "$(echo "$last" | awk '{ print $2 " " $3 }')" = "$pumpd_pid OFF" ] || fail "last relay command '$last', want '$pumpd_pid OFF'"
grep -q 'dropped: connection closed; relay OFF (run stopped' "$d/pumpd.err" || fail "pumpd did not log the drop mid-run"
start_hub
wait_until 10 '[ "$(count "LOCKOUT UNFINISHED_WATERING")" -eq 1 ]' || fail "no UNFINISHED_WATERING lockout"
sleep 8
[ "$(count WATER_INTENT)" -eq 1 ] || fail "watered again after the crash"
[ "$(relay)" = 0 ]                || fail "relay came back on while locked out"
echo "3. crash mid-dose: PASS (relay OFF by pumpd $pumpd_pid when the link dropped, LOCKOUT UNFINISHED_WATERING after the restart)"

"$BIN/plantctl" -d "$d" status | sed -n '1,4p'

# ---------------------------------------------------------------- 4. soil reads exactly 0
# In M3 the probe read exactly 0 in air, so 0 may mean "out of the soil". The engine rules are in
# test_blocks.c and test_verify.c; this checks that a 0 coming through the REAL sampler and hub
# ends up in the log as SOIL_RAIL (0x08) at once, and that it clears after 5 good readings.
exec 3>&-
d="$root/zero"; mkdir -p "$d"; : > "$d/hub.err"
start_hub
mkfifo "$d/uno"
exec 3<>"$d/uno"
$RUNNER "$BIN/sampler" -D "$d/uno" -d "$d" 2>"$d/sampler.err" 3>&- &
pids="$pids $!"
send()   { printf 'SOIL,%s,DIST,10.0\r\n' "$1" >&3; sleep 0.2; }  # paced like an Uno, not a burst
soil_n() { log | awk '$5 == "soil"' | wc -l; }
printf 'X\r\n' >&3                      # the sampler drops the first line after opening
for v in 300 300 300 0 300 300 300 300 300; do send $v; done
wait_until 10 '[ "$(soil_n)" -eq 9 ]' || fail "the 9 soil readings were not logged"
# Each BLOCKS record after the 0, with how many good soil readings had come in since it.
seen=$(log | awk '$5 == "soil" { if ($6 == 0) { z = 1; g = 0 } else if (z) g++; next }
                  z && $6 == "BLOCKS" { print g, $7 }')
echo "$seen" | {
    set_at_once=0; cleared_at_5=0
    while read -r g b; do
        if [ "$g" -lt 5 ]; then
            [ $(( b & 0x08 )) -ne 0 ] || exit 1      # cleared too early
            [ "$g" -ne 0 ] || set_at_once=1
        elif [ "$g" -eq 5 ] && [ $(( b & 0x08 )) -eq 0 ]; then
            cleared_at_5=1
        fi
    done
    [ $set_at_once = 1 ] && [ $cleared_at_5 = 1 ]
} || { echo "$seen"; fail "want SOIL_RAIL (0x08) logged right after the 0 and cleared by the 5th good reading"; }
after0=$(echo "$seen" | awk '$1 == 0 { print $2; exit }')
echo "4. soil reads 0: PASS (BLOCKS $after0 logged right after the 0; cleared by the 5th good reading)"
echo "it_engine: PASS"
