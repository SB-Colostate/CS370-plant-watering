#!/bin/sh
# Integration: clearing a lockout with `plantctl ack` through the REAL hub (MSG_ACK on hub.sock,
# water_ack, ACK + ACK_SAVED in the log), plus a stand-in hub (fakehub) to test what plantctl
# accepts as confirmation. Fixture logs (mkevents), not measurements; no hardware.
# plantctl ack exits: 0 acknowledged, 5 no active lockout, 6 other lockout, 7 no hub, 8 timeout.
set -eu
BIN=${BIN:?BIN not set}
RUNNER=${RUNNER:-}
root=$(mktemp -d "${TMPDIR:-/tmp}/plant-it-XXXXXX")
pids=""
cleanup() { for p in $pids; do kill -9 "$p" 2>/dev/null || true; done; rm -rf "$root"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; [ -f "$d/hub.err" ] && tail -n 20 "$d/hub.err"; exit 1; }

log()    { "$BIN/plantctl" -d "$d" tail 1000000 2>/dev/null; }
count()  { log | grep -c "$1" || true; }
lockout() { "$BIN/plantctl" -d "$d" status | sed -n 's/^lockout:    //p'; }
wait_until() {
    n=$(( $1 * 10 )); shift
    while ! eval "$1"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.1; done
}
# ack EXPECTED_EXIT ARGS...: run plantctl ack, check its exit code
ack() {
    want=$1; shift
    set +e; out=$($RUNNER "$BIN/plantctl" -d "$d" "$@" 2>&1); got=$?; set -e
    echo "   plantctl $*: exit $got: $out"
    [ "$got" = "$want" ] || fail "plantctl $* exited $got, want $want"
}
start_hub() {
    before=$(grep -c 'water: replayed' "$d/hub.err" 2>/dev/null || true)
    $RUNNER "$BIN/hub" -d "$d" -t 2>>"$d/hub.err" &
    hub_pid=$!; pids="$pids $hub_pid"
    wait_until 20 '[ "$(grep -c "water: replayed" "$d/hub.err")" -gt "$before" ]' || fail "hub did not start"
}
stop_hub() { kill "$hub_pid"; wait "$hub_pid" 2>/dev/null || true; }
alive()    { kill -0 "$hub_pid" 2>/dev/null || fail "hub exited"; }

# A log locked out for PUMP_NO_FLOW (1): intent, fault DIAG, LOCKOUT.
d="$root/hub"; mkdir "$d"; : > "$d/hub.err"
"$BIN/mkevents" "$d" 5:20000 6:2 7:1
sock="$d/hub.sock"

# 1. No hub: nothing is sent.
ack 7 ack PUMP_NO_FLOW
echo "1. no hub running: PASS"

start_hub
[ "$(stat -c %a "$sock")" = 600 ] || fail "hub.sock mode $(stat -c %a "$sock"), want 600"
lockout | grep -q '^PUMP_NO_FLOW' || fail "fixture not locked out: $(lockout)"
echo "2. hub.sock is 0600: PASS"

# 3. Another reason: plantctl refuses before sending; the hub logs no ACK.
ack 6 ack LEAK_OR_PROBE_OUT
ack 1 ack NOT_A_REASON
grep -q 'hub: ACK of' "$d/hub.err" && fail "3: something reached the hub"
echo "3. wrong / unknown reason refused by plantctl: PASS"

# 4. The hub is the authority: a valid ACK datagram for another reason changes nothing.
"$BIN/hubmsg" "$sock" value=2
wait_until 5 'grep -q "ACK of LEAK_OR_PROBE_OUT ignored" "$d/hub.err"' || fail "4: hub did not ignore it"
[ "$(count ' ACK')" = 0 ] || fail "4: an ACK was logged"
alive
echo "4. hub ignores an ACK for a reason it is not locked out for: PASS"

# 5. Malformed ACKs: rejected, nothing logged, hub keeps running.
for bad in value=0 value=10 value=-1 pad0=1 pad1=1 flags=1 seq=5 sensor=1; do "$BIN/hubmsg" "$sock" "$bad"; done
"$BIN/hubmsg" "$sock" len=31; "$BIN/hubmsg" "$sock" len=40          # wrong length
"$BIN/hubmsg" "$sock" magic=0; "$BIN/hubmsg" "$sock" version=2      # not an ACK at all
"$BIN/hubmsg" "$sock" type=3
sleep 0.5; alive
[ "$(count ' ACK')" = 0 ] || fail "5: an ACK was logged"
# rejections are logged rate-limited (the first of every 60); all are counted (checked in 9)
grep -q 'ACK rejected (unknown lockout reason' "$d/hub.err" || fail "5: rejection not reported"
lockout | grep -q '^PUMP_NO_FLOW' || fail "5: no longer locked out"
echo "5. malformed / truncated / oversized ACKs rejected: PASS"

# 6. Sensor traffic is unchanged: an ACK between two samples of one sampler is neither a restart
#    nor a gap.
"$BIN/hubmsg" "$sock" type=1 sensor=1 value=500 pid=4242 seq=0
"$BIN/hubmsg" "$sock" value=3                                        # valid ACK, other reason
"$BIN/hubmsg" "$sock" type=1 sensor=1 value=501 pid=4242 seq=1
wait_until 5 '[ "$(count "  501 raw")" = 1 ]' || fail "6: samples not logged"
[ "$(count 'SAMPLER_RESTART pid=4242')" = 1 ] || fail "6: restart count"
[ "$(count 'GAP')" = 0 ] || fail "6: a GAP was logged"
echo "6. samples around an ACK: logged, no restart or gap: PASS"

# 7. The real acknowledgement: ACK then ACK_SAVED, adjacent, and the lockout is gone.
ack 0 -w 5000 ack PUMP_NO_FLOW
pair=$(log | grep -A1 ' ACK cleared=PUMP_NO_FLOW' | awk '{ $2 = $3 = $4 = ""; print }' | tr -s ' ' | cut -d' ' -f3-)
[ "$pair" = "ACK cleared=PUMP_NO_FLOW
ACK_SAVED PUMP_NO_FLOW" ] || fail "7: ACK and ACK_SAVED not adjacent: $pair"
[ "$(lockout)" = none ] || fail "7: still locked: $(lockout)"
alive
echo "7. plantctl ack clears the lockout (ACK + ACK_SAVED): PASS"

# 8. Again: nothing to acknowledge.
ack 5 ack PUMP_NO_FLOW
echo "8. second ack: no active lockout: PASS"

# 9. Restart: the pair is replayed, still unlocked.
stop_hub
# counters so far: ACKs from 4, 6, 7; the 8 rejected ACKs of 5; the 5 non-ACK datagrams of 5
grep -q 'received=2 rejected=5 acks=11 acks_rejected=8 ' "$d/hub.err" || fail "9: hub counters: $(grep 'hub: exit' "$d/hub.err")"
start_hub
[ "$(lockout)" = none ] || fail "9: locked again after restart: $(lockout)"
grep -q 'water: replayed .* engine IDLE (lock NONE)' "$d/hub.err" || fail "9: hub resumed locked"
ack 5 ack 1
stop_hub
echo "9. survives a hub restart: PASS"

# ---- stand-in hub: what plantctl counts as confirmation
# fake NAME HOLD_S RECORDS...: fresh dir locked for PUMP_NO_FLOW, with an OLD pair before the
# current lockout; a fakehub that appends RECORDS once the request arrives.
fake() {
    d="$root/$1"; mkdir "$d"; hold=$2; shift 2
    "$BIN/mkevents" "$d" 7:1 8:1 11:1 7:1      # old lockout, old pair, current lockout
    "$BIN/fakehub" "$d" "$hold" "$@" 2>"$d/fake.err" &
    fake_pid=$!; pids="$pids $fake_pid"
    wait_until 10 '[ -e "$d/fakehub.ready" ]' || fail "fakehub did not start"
}
fake old 3                       # appends nothing
ack 8 -w 500 ack PUMP_NO_FLOW
echo "10. an older ACK + ACK_SAVED already in the log is not confirmation: PASS"
fake unconfirmed 3 8:1
ack 8 -w 500 ack PUMP_NO_FLOW
echo "$out" | grep -q 'ACK was logged without its ACK_SAVED' || fail "11: no mention of the lone ACK"
echo "11. a new ACK without ACK_SAVED: still locked, timeout: PASS"
fake interrupted 3 8:1 9:0 11:1
ack 8 -w 500 ack PUMP_NO_FLOW
echo "12. ACK and ACK_SAVED with a record between them: not confirmation: PASS"
fake stopped 0 8:1
ack 7 -w 3000 ack PUMP_NO_FLOW
echo "$out" | grep -q 'stopped before confirming' || fail "13: wrong message"
echo "13. hub stops after the ACK, before ACK_SAVED: reported, still locked: PASS"
fake pair 3 8:1 11:1
ack 0 -w 3000 ack PUMP_NO_FLOW
echo "14. a new adjacent pair is confirmation: PASS"
wait "$fake_pid" 2>/dev/null || true

# 15. Sender authentication (needs root to send as another uid).
if [ "$(id -u)" = 0 ] && command -v setpriv >/dev/null; then
    d="$root/auth"; mkdir "$d"; : > "$d/hub.err"; sock="$d/hub.sock"
    "$BIN/mkevents" "$d" 5:20000 6:2 7:1
    start_hub
    cp "$BIN/hubmsg" "$root/hubmsg"; chmod 755 "$root/hubmsg"; chmod 711 "$root" "$d"
    nobody="setpriv --reuid=65534 --regid=65534 --clear-groups"
    # socket 0600: another user cannot even send
    $nobody "$root/hubmsg" "$sock" 2>/dev/null && fail "15: another user could send to a 0600 socket"
    # even if the socket's mode were opened up, the hub rejects that user's ACK
    chmod 666 "$sock"
    $nobody "$root/hubmsg" "$sock" || fail "15: send as nobody failed"
    wait_until 5 'grep -q "ACK rejected (sender is not the hub.s user; uid 65534" "$d/hub.err"' || fail "15: not rejected"
    [ "$(count ' ACK')" = 0 ] || fail "15: an ACK was logged"
    lockout | grep -q '^PUMP_NO_FLOW' || fail "15: no longer locked out"
    alive; stop_hub
    echo "15. ACK from another uid: cannot send (0600); with the mode opened, rejected by uid: PASS"
else
    echo "15. sender authentication: SKIP (run as root to test another uid)"
fi

echo "it_plantctl_ack: PASS"
