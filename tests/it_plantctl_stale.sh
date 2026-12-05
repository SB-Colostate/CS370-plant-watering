#!/bin/sh
# Integration: `plantctl status` says whether each sensor is fresh by the engine's own rule (a
# reading within stale_ms, 5 s by default), and never shows an old reading as current: not after
# a hub restart, not after a reboot (CLOCK_MONOTONIC starts over), not after a wall-clock step.
# Ages are relative to when mksamples ran; fixture values, not measurements.
set -eu
BIN=${BIN:?BIN not set}
RUNNER=${RUNNER:-}

d=$(mktemp -d /tmp/plant-it-XXXXXX)
trap 'rm -rf "$d"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
n=0
# case NAME SPEC...: fresh data dir with these samples, then plantctl status into $out
case_() {
    n=$((n + 1)); dir="$d/$n"; mkdir "$dir"
    name=$1; shift
    "$BIN/mksamples" "$dir" "$@" || fail "$name: mksamples"
    out=$($RUNNER "$BIN/plantctl" -d "$dir" status) || fail "$name: plantctl status exited $?"
}
# line LABEL PATTERN: the line starting with LABEL must match the extended regex PATTERN
line() {
    got=$(echo "$out" | grep "^$1" || true)
    echo "$got" | grep -Eq "$2" || { echo "$out"; fail "$name: want /$2/, got: $got"; }
}

case_ "1. fresh" soil:600:500 level:1200:500
line soil:  '^soil: +600 raw +seq 1 +fresh \(reading [0-9.]+ s old\)$'
line level: '^level: +120\.0 cm +seq 2 +fresh \(reading [0-9.]+ s old\)$'
echo "1. fresh: PASS"

case_ "2. stale" soil:600:30000 level:1200:45000
line soil:  '^soil: +600 raw +seq 1 +STALE: no reading for 3[0-9]\.[0-9] s \(engine limit 5\.0 s\)$'
line level: '^level: +120\.0 cm +seq 2 +STALE: no reading for 4[5-9]\.[0-9] s \(engine limit 5\.0 s\)$'
echo "2. stale: PASS"

case_ "3. missing" soil:600:500
line soil:  'fresh'
line level: '^level: +no samples$'
echo "3. missing sensor: PASS"

case_ "4. no valid reading yet" soil:2000:500 level:noecho:500
line soil:  '^soil: +2000 raw +seq 1 +NO VALID READING in the log$'
line level: '^level: +NO_ECHO +seq 2 +NO VALID READING in the log$'
echo "4. samples but no valid reading: PASS"

# NO_ECHO is a sample, not a reading: it must not refresh the level
case_ "5a. old echo, new NO_ECHO" level:1200:30000 level:noecho:200
line level: '^level: +NO_ECHO +seq 2 +STALE: no reading for 3[0-9]\.[0-9] s \(engine limit 5\.0 s\); last reading 120\.0 cm \(seq 1\)$'
case_ "5b. recent echo, new NO_ECHO" level:1200:1000 level:noecho:200
line level: '^level: +NO_ECHO +seq 2 +fresh \(reading [0-9.]+ s old\); last reading 120\.0 cm \(seq 1\)$'
echo "5. NO_ECHO doesn't refresh the level: PASS"

# A hub restart (same boot) writes a START after the samples; the age still counts from the sample
case_ "6a. restart, old reading" soil:600:30000 restart
echo "$out" | grep -q '^last START: seq 2 ' || { echo "$out"; fail "$name: restart START missing"; }
line soil: 'STALE: no reading for 3[0-9]\.[0-9] s'
case_ "6b. restart, recent reading" soil:600:1000 restart
line soil: 'fresh \(reading [0-9.]+ s old\)'
echo "6. hub restart: PASS"

# Earlier boot: a reading whose mono_ns is only 2 s behind now but whose wall clock is an hour
# old (the old boot ran longer than this one has). Ages from mono alone would say "2 s".
case_ "7a. earlier boot, small mono" soil:600:2000:3600000
line soil: '^soil: +600 raw +seq 1 +STALE: age unknown \(last reading is from an earlier boot or before a clock change\)$'
case_ "7b. earlier boot, mono in the future" level:1200:-60000
line level: 'STALE: age unknown'
# Same boot, wall clock stepped forward an hour after the reading (e.g. NTP at boot)
case_ "7c. clock step" soil:600:1000:3601000
line soil: 'STALE: age unknown'
# 1 s of wall-clock skew is within the tolerance (wall_s has 1 s resolution): still fresh
case_ "7d. small skew" soil:600:2000:3000
line soil: 'fresh \(reading 2\.[0-9] s old\)'
echo "7. reboot / clock step never look current: PASS"

echo "it_plantctl_stale: PASS"
