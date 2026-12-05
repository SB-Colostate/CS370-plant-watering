#!/bin/sh
# Integration: the watering-engine event records (kinds 5-11) survive the store and plantctl
# names them, and `plantctl status` reports the engine's state from them. Fixture values, not
# measurements. Record kinds: 5 WATER_INTENT, 6 DIAG, 7 LOCKOUT, 8 ACK, 9 PHASE, 10 BLOCKS,
# 11 ACK_SAVED. A lockout is cleared only by an ACK immediately followed by its ACK_SAVED.
set -eu
BIN=${BIN:?BIN not set}
RUNNER=${RUNNER:-}
export TZ=UTC    # wall_s = 1 in every fixture record: 1970-01-01 00:00:01

d=$(mktemp -d /tmp/plant-it-XXXXXX)
holder=
trap '[ -z "$holder" ] || kill "$holder" 2>/dev/null; rm -rf "$d"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
T="1970-01-01 00:00:01"
mkdir "$d/tail" "$d/2" "$d/3" "$d/4" "$d/6" "$d/7"

"$BIN/mkevents" "$d/tail"    # START + 7 engine events
out=$($RUNNER "$BIN/plantctl" -d "$d/tail" tail 7)
echo "$out"
rows=$(echo "$out" | tail -n +2 | awk '{ $2 = $3 = $4 = ""; print }' | tr -s ' ' | sed 's/^ *//')
want="1 system WATER_INTENT dose=20000ms
2 system DIAG OK
3 system LOCKOUT UNFINISHED_WATERING
4 system ACK cleared=UNFINISHED_WATERING
5 system ACK_SAVED UNFINISHED_WATERING
6 system PHASE WATERING
7 system BLOCKS 0x41"
[ "$rows" = "$want" ] || { echo "got:"; echo "$rows"; fail "event rows differ"; }

# status still works on a log full of events (no soil/level samples in it)
out=$($RUNNER "$BIN/plantctl" -d "$d/tail" status)
echo "$out"
echo "$out" | grep -q '^records:    8 (last seq 7)$' || fail "status record count"
echo "$out" | grep -q '^soil:       no samples$'    || fail "status soil"

# ---- the engine's state in `status`
# status DIR: run plantctl status on DIR into $out
status() { out=$($RUNNER "$BIN/plantctl" -d "$1" status) || fail "plantctl status $1 exited $?"; }
# want SCENARIO LABEL TEXT: the line starting with LABEL must be exactly LABEL TEXT
want() {
    line=$(echo "$out" | grep "^$2" || true)
    [ "$line" = "$2$3" ] || { echo "$out"; fail "$1: want '$2$3', got '$line'"; }
}

# 1. The default fixture: the lockout was acknowledged; phase/blocks/diag/water are the latest.
status "$d/tail"
want 1 "phase:      " "WATERING (seq 6 at $T)"
want 1 "blocks:     " "0x41 SOIL_STALE RATE_LIMIT (seq 7 at $T)"
want 1 "lockout:    " "none"
want 1 "last diag:  " "OK (seq 2 at $T)"
want 1 "last water: " "dose 20000 ms (seq 1 at $T), result DIAG OK (seq 2)"
want 1 "note:       " "no hub is running; phase and blocks are as last logged"
echo "1. acknowledged lockout, latest phase/blocks/diag/watering: PASS"

# 2. A lockout logged the normal way: fault DIAG, LOCKOUT, PHASE LOCKOUT.
"$BIN/mkevents" "$d/2" 5:20000 6:2 7:1 9:5
status "$d/2"
want 2 "phase:      " "LOCKOUT (seq 4 at $T)"
want 2 "lockout:    " "PUMP_NO_FLOW (seq 3 at $T)"
want 2 "last diag:  " "PUMP_NO_FLOW (seq 2 at $T)"
want 2 "last water: " "dose 20000 ms (seq 1 at $T), result DIAG PUMP_NO_FLOW (seq 2)"
# ...and after an ACK + ACK_SAVED, a new lockout is reported with its own record, not the cleared one.
mkdir "$d/2b" "$d/2c"
"$BIN/mkevents" "$d/2b" 7:1 8:1 11:1 5:20000 6:3 7:2
status "$d/2b"
want 2 "lockout:    " "LEAK_OR_PROBE_OUT (seq 6 at $T)"
# ...but an ACK without its ACK_SAVED (its save was never confirmed) clears nothing.
"$BIN/mkevents" "$d/2c" 7:1 8:1
status "$d/2c"
want 2 "lockout:    " "PUMP_NO_FLOW (seq 1 at $T)"
echo "2. lockout with its LOCKOUT record (a new one after ACK + ACK_SAVED; ACK alone clears nothing): PASS"

# 3. The LOCKOUT record itself was lost: the fault DIAG still locks out, as on a hub restart.
#    The last logged phase (VERIFYING) is not what the engine is in.
"$BIN/mkevents" "$d/3" 5:20000 9:4 6:2
status "$d/3"
want 3 "phase:      " "LOCKOUT (rebuilt from the log)"
want 3 "lockout:    " "PUMP_NO_FLOW (rebuilt from the log)"
echo "3. lockout rebuilt from a fault DIAG: PASS"

# 4. An intent with no result and no hub: an unfinished watering the next hub will lock out on.
"$BIN/mkevents" "$d/4" 7:1 8:1 11:1 5:20000
status "$d/4"
want 4 "lockout:    " "UNFINISHED_WATERING (rebuilt from the log; no LOCKOUT record yet, the hub logs it when it starts)"
want 4 "last water: " "dose 20000 ms (seq 4 at $T), no result yet"
echo "4. unfinished watering, no hub: PASS"

# 5. The same log while a hub holds LOCK: that intent is the watering going on now.
command -v flock >/dev/null || fail "flock(1) not installed (util-linux)"
flock -x "$d/4/LOCK" sleep 30 &
holder=$!
i=0
until $RUNNER "$BIN/plantctl" -d "$d/4" status | grep -q 'hub running (LOCK held)'; do
    i=$((i + 1)); [ $i -lt 50 ] || fail "5: LOCK never showed as held"; sleep 0.1
done
status "$d/4"
want 5 "lockout:    " "none (watering in progress: intent seq 4 has no result yet)"
echo "$out" | grep -q '^note:' && fail "5: note printed while a hub holds LOCK"
kill "$holder"; wait "$holder" 2>/dev/null || true; holder=
echo "5. intent with no result while a hub runs: PASS"

# 6. Three INCONCLUSIVE results in a row (CFG_ENG_MAX_INCONCLUSIVE) lock out, even with no LOCKOUT
#    record: the hub's replay resumes that lockout without logging it again.
"$BIN/mkevents" "$d/6" 5:20000 6:5 5:20000 6:5 5:20000 6:5
status "$d/6"
want 6 "lockout:    " "TOO_MANY_INCONCLUSIVE (rebuilt from the log)"
want 6 "last diag:  " "INCONCLUSIVE (seq 6 at $T)"
echo "6. too many INCONCLUSIVE: PASS"

# 7. PHASE and BLOCKS from an earlier hub run (before the last START) are not shown.
"$BIN/mkevents" "$d/7" 9:3 10:0x41
"$BIN/mkevents" "$d/7" 6:1    # opening the store again appends a second START (seq 3)
status "$d/7"
want 7 "phase:      " "not logged since the last START"
want 7 "blocks:     " "not logged since the last START"
want 7 "lockout:    " "none"
want 7 "last diag:  " "OK (seq 4 at $T)"
want 7 "last water: " "none"
echo "7. phase/blocks from an earlier hub run: PASS"

echo "it_plantctl_events: PASS"
