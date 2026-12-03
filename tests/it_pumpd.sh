#!/bin/sh
# pumpd as its own process, through its socket, with the SIMULATED relay file (no hardware).
# Stand-in hubs: tests/pumpcli.c (HELLO, then ALIVE every 200 ms, commands from a FIFO).
#  1. startup with the relay left ON: OFF before anyone can connect
#  2. a dose ends by itself; STOP ends one early
#  3. a second hub is rejected (BUSY) and can't touch the running dose
#  4. hub hung (SIGSTOP): pumpd switches OFF after ~5 s on its own (HUB_SILENT), and connection
#     attempts from other clients meanwhile do not delay it
#  5. hub killed mid-dose: OFF at once
#  6. no HELLO, garbage, a short packet, a second HELLO: dropped; a running dose stops
#  7. pumpd killed mid-dose: relay stays as it was; the restarted pumpd switches it OFF first
#  8. a second pumpd exits without touching the relay
#  9. SIGTERM mid-dose: OFF, STOPPED SHUTDOWN to the hub, exit 0, socket removed
# 10. --heartbeat-fd: one status line a second
set -eu
BIN=${BIN:?BIN not set}
RUNNER=${RUNNER:-}
root=$(mktemp -d "${TMPDIR:-/tmp}/plant-pumpd-XXXXXX")
d="$root/d"; mkdir -p "$d"; : > "$d/pumpd.err"
pids=""
cleanup() { for p in $pids; do kill -CONT "$p" 2>/dev/null || true; kill -9 "$p" 2>/dev/null || true; done; rm -rf "$root"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; for f in "$d"/*.err "$d"/*.out; do [ -f "$f" ] && { echo "--- $f"; tail -n 12 "$f"; }; done; exit 1; }
relay() { cat "$d/pump.sim" 2>/dev/null || echo "?"; }
wait_until() { n=$(( $1 * 20 )); shift; while ! eval "$1"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.05; done; }
count() { grep -c "$2" "$d/$1.out" 2>/dev/null || true; }
ons() { grep -c ' ON$' "$d/pump.sim.log" 2>/dev/null || true; }
# ms the relay was ON in its last ON -> OFF pair (pump.sim.log: "<mono ns> <pid> ON|OFF")
last_on_ms() { awk '$3 == "ON" { on = $1 } $3 == "OFF" && on { off = $1 } END { print int((off - on) / 1000000) }' "$d/pump.sim.log"; }

start_pumpd() {
    before=$(grep -c 'listening on' "$d/pumpd.err" || true)
    $RUNNER "$BIN/pumpd" --sim -d "$d" "$@" 2>>"$d/pumpd.err" &
    pd=$!; pids="$pids $pd"
    wait_until 20 '[ "$(grep -c "listening on" "$d/pumpd.err")" -gt "$before" ]' || fail "pumpd did not start"
}
# client NAME FD [pumpcli flags]: commands go in with `say NAME CMD`, output in $d/NAME.out
client() {
    n=$1 fd=$2; shift 2
    mkfifo "$d/$n.in"
    eval "exec $fd<>\"\$d/\$n.in\""
    "$BIN/pumpcli" "$@" "$d" < "$d/$n.in" > "$d/$n.out" 2>&1 &
    eval "${n}_pid=$!; ${n}_fd=$fd"; pids="$pids $!"
}
say() { eval "printf '%s\n' \"\$2\" >&\$${1}_fd"; }
connected() { wait_until 5 "grep -q '^CONNECTED' \"\$d/$1.out\"" || fail "client $1 did not connect"; }

# ---------------------------------------------------------------- 1
echo 1 > "$d/pump.sim"
start_pumpd
[ "$(relay)" = 0 ] || fail "relay not OFF after startup"
[ "$(head -n 1 "$d/pump.sim.log" | awk '{ print $2 " " $3 }')" = "$pd OFF" ] || fail "first relay command was not pumpd's OFF"
echo "1. startup with the relay left ON: PASS (OFF by pid $pd before listening)"

# ---------------------------------------------------------------- 2
client a 5; connected a
say a "start 1500"
wait_until 3 '[ "$(count a "^STARTED seq=1 ")" = 1 ] && [ "$(relay)" = 1 ]' || fail "dose did not start"
wait_until 4 '[ "$(count a "^STOPPED seq=1 .*why=DOSE_DONE state=OFF")" = 1 ]' || fail "dose did not end by itself"
[ "$(relay)" = 0 ] || fail "relay on after the dose"
ran=$(last_on_ms); [ "$ran" -ge 1450 ] && [ "$ran" -le 1800 ] || fail "1500 ms dose ran $ran ms"
say a "start 20000"
wait_until 3 '[ "$(count a "^STARTED seq=2 ")" = 1 ]' || fail "second dose did not start"
say a "stop"
wait_until 3 '[ "$(count a "^STOPPED seq=2 .*why=STOPPED state=OFF")" = 1 ]' || fail "STOP did not end the run"
[ "$(relay)" = 0 ] || fail "relay on after STOP"
echo "2. dose and STOP: PASS (1500 ms dose ran $ran ms)"

# ---------------------------------------------------------------- 3
say a "start 2500"
wait_until 3 '[ "$(count a "^STARTED seq=4 ")" = 1 ]' || fail "dose 3 did not start"
client b 6
# Refused: never CONNECTED, and pumpd logs BUSY for its pid. (The REJECT packet itself is best
# effort: pumpd closes at once, so the client may see a reset instead.)
wait_until 5 'grep -q "^ERROR" "$d/b.out"' || fail "second hub was not refused"
grep -q "rejected a connection from pid $b_pid: BUSY" "$d/pumpd.err" || fail "BUSY not logged for pid $b_pid"
[ "$(relay)" = 1 ] || fail "the running dose was affected by the second hub"
wait_until 4 '[ "$(count a "^STOPPED seq=4 .*why=DOSE_DONE")" = 1 ]' || fail "first hub lost its dose"
echo "3. second hub: PASS (refused BUSY, running dose untouched)"

# ---------------------------------------------------------------- 4
say a "start 60000"
wait_until 3 '[ "$(count a "^STARTED seq=5 ")" = 1 ]' || fail "dose 4 did not start"
kill -STOP "$a_pid"
# Only valid messages from THE hub keep a run going: six refused connection attempts while it is
# silent must not delay the cutoff.
busy=$(grep -c ': BUSY' "$d/pumpd.err" || true)
for i in 1 2 3 4 5 6; do "$BIN/pumpcli" "$d" </dev/null >/dev/null 2>&1 || true; sleep 0.5; done
[ "$(grep -c ': BUSY' "$d/pumpd.err")" -eq $((busy + 6)) ] || fail "connection attempts were not all refused BUSY"
sleep 0.5
[ "$(relay)" = 1 ] || fail "relay went OFF before the hub-silence timeout"
wait_until 4 '[ "$(relay)" = 0 ]' || fail "hung hub: relay still ON"
ran=$(last_on_ms); [ "$ran" -ge 4500 ] && [ "$ran" -le 6000 ] || fail "hung hub: OFF after $ran ms, want ~5000"
grep -q 'run ended (HUB_SILENT)' "$d/pumpd.err" || fail "pumpd did not report HUB_SILENT"
kill -CONT "$a_pid"
wait_until 3 '[ "$(count a "^STOPPED seq=5 .*why=HUB_SILENT state=OFF")" = 1 ]' || fail "hub did not get STOPPED HUB_SILENT"
echo "4. hub hung (SIGSTOP): PASS (OFF by pumpd itself after $ran ms ON, HUB_SILENT; 6 refused connections did not delay it)"

# ---------------------------------------------------------------- 5
say a "start 60000"
wait_until 3 '[ "$(count a "^STARTED seq=6 ")" = 1 ]' || fail "dose 5 did not start"
sleep 0.5
kill -9 "$a_pid"
wait_until 1 '[ "$(relay)" = 0 ]' || fail "hub killed: relay still ON"
ran=$(last_on_ms); [ "$ran" -ge 450 ] && [ "$ran" -le 1000 ] || fail "hub killed after ~500 ms ON: OFF after $ran ms"
grep -q "hub pid $a_pid dropped: connection closed; relay OFF" "$d/pumpd.err" || fail "drop not logged"
echo "5. hub killed mid-dose: PASS (killed ~500 ms into the dose, relay ON $ran ms in total)"

# ---------------------------------------------------------------- 6
before=$(ons)
client c 7 -n; connected c
say c "start 5000"
wait_until 3 'grep -q "^CLOSED" "$d/c.out"' || fail "START without HELLO was not dropped"
grep -q "^REJECT .*value=3" "$d/c.out" || fail "no REJECT NO_HELLO"
client e 8 -n; connected e                          # says nothing at all
wait_until 3 'grep -q "^CLOSED" "$d/e.out"' || fail "silent connection not dropped after PUMPD_HELLO_MS"
[ "$(ons)" = "$before" ] || fail "relay switched ON for a client without HELLO"
for bad in garbage short hello; do
    client "x$bad" 9; connected "x$bad"
    say "x$bad" "start 60000"
    wait_until 3 "[ \"\$(count x$bad '^STARTED')\" = 1 ] && [ \"\$(relay)\" = 1 ]" || fail "$bad: dose did not start"
    say "x$bad" "$bad"
    wait_until 2 '[ "$(relay)" = 0 ]' || fail "$bad: relay still ON after a bad message"
    wait_until 2 "grep -q '^CLOSED' \"\$d/x$bad.out\"" || fail "$bad: client not dropped"
    exec 9>&-
done
grep -q 'protocol error: bad magic' "$d/pumpd.err" && grep -q 'protocol error: wrong length' "$d/pumpd.err" &&
    grep -q 'protocol error: HELLO again' "$d/pumpd.err" || fail "protocol errors not logged"
echo "6. no HELLO / garbage / short / second HELLO: PASS (dropped; never ON without HELLO; running dose stopped)"

# ---------------------------------------------------------------- 7
client g 5; connected g
say g "start 60000"
wait_until 3 '[ "$(count g "^STARTED")" = 1 ] && [ "$(relay)" = 1 ]' || fail "dose 7 did not start"
kill -9 "$pd"
set +e; { wait "$pd"; } 2>/dev/null; set -e
sleep 0.3
[ "$(relay)" = 1 ] || fail "simulated relay changed by itself after pumpd died (it must latch, like a real one)"
wait_until 2 'grep -q "^CLOSED" "$d/g.out"' || fail "hub did not see pumpd die"
lines=$(wc -l < "$d/pump.sim.log")
start_pumpd
[ "$(tail -n +"$((lines + 1))" "$d/pump.sim.log" | head -n 1 | awk '{ print $2 " " $3 }')" = "$pd OFF" ] \
    || fail "restarted pumpd's first relay command was not OFF"
[ "$(relay)" = 0 ] || fail "relay not OFF after restart"
exec 5>&-
client h 5; connected h                            # the stale socket was replaced
echo "7. pumpd killed mid-dose: PASS (relay latched ON; restart switched it OFF first; new hub accepted)"

# ---------------------------------------------------------------- 8
say h "start 3000"
wait_until 3 '[ "$(count h "^STARTED")" = 1 ] && [ "$(relay)" = 1 ]' || fail "dose 8 did not start"
lines=$(wc -l < "$d/pump.sim.log")
set +e; "$BIN/pumpd" --sim -d "$d" 2>"$d/second.err"; rc=$?; set -e
[ $rc -eq 1 ] || fail "second pumpd exit $rc, want 1"
[ "$(wc -l < "$d/pump.sim.log")" = "$lines" ] && [ "$(relay)" = 1 ] || fail "second pumpd touched the relay"
wait_until 4 '[ "$(count h "why=DOSE_DONE")" = 1 ]' || fail "first pumpd's dose disturbed"
echo "8. second pumpd: PASS (exit 1, relay untouched)"

# ---------------------------------------------------------------- 9
say h "start 60000"
wait_until 3 '[ "$(count h "^STARTED")" = 2 ]' || fail "dose 9 did not start"
kill -TERM "$pd"
set +e; wait "$pd"; rc=$?; set -e
[ $rc -eq 0 ] || fail "pumpd exit $rc on SIGTERM"
[ "$(relay)" = 0 ] || fail "relay ON after SIGTERM"
[ ! -e "$d/pumpd.sock" ] || fail "socket left behind"
wait_until 2 '[ "$(count h "why=SHUTDOWN state=OFF")" = 1 ]' || fail "hub not told STOPPED SHUTDOWN"
echo "9. SIGTERM mid-dose: PASS (OFF, exit 0, socket removed, hub told SHUTDOWN)"

# ---------------------------------------------------------------- 10
start_pumpd --heartbeat-fd 3 3>"$d/heartbeat"
sleep 2.5
[ "$(grep -c '^pumpd pid=.* state=OFF hub=down' "$d/heartbeat")" -ge 2 ] || fail "no heartbeat lines"
kill -TERM "$pd"; set +e; wait "$pd"; set -e
echo "10. heartbeat: PASS ($(wc -l < "$d/heartbeat") lines in ~2.5 s)"
echo "it_pumpd: PASS"
