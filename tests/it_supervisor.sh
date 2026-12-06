#!/bin/sh
# supervisor skeleton: start, stop and logging, with pumpd's SIMULATED relay (no hardware).
#  1. pumpd, hub and plantweb start under the supervisor and stay up; plantweb serves the page on
#     its --web-port (every run here gets its own port, never the real 8370)
#  2. every line on the supervisor's stderr is "<YYYY-MM-DDTHH:MM:SS.mmm> [name] ...", and the
#     children's own lines come through
#  3. no supervisor fd leaks into the children: above fd 2 only their own files, and fd 3, the
#     heartbeat pipe passed on purpose (plantweb also has its own signalfd: at most one)
#  4. a child that exits is logged: with no Uno attached the sampler exits 3; its own error line
#     comes first, then "[supervisor] sampler (pid N) exited 3 (EXIT_DEVICE)". If a Uno is
#     attached the sampler keeps running and this is reported as SKIP, not PASS.
#  5. SIGTERM: pumpd, hub and plantweb stop on their own (exit 0, not SIGKILL), no child is left, the
#     supervisor exits 0 within CFG_STOP_GRACE_MS (3000) + 2 s, the relay file reads OFF
#  6. SIGKILL fallback: a second supervisor in a new dir, hub frozen (SIGSTOP) so it can't act on
#     SIGTERM. The hub is SIGKILLed once CFG_STOP_GRACE_MS has passed (not before), pumpd still
#     exits 0, no child is left, the supervisor exits 0, all within the grace + 2 s.
# Restarts, with -t (TEST ONLY short backoff: 100 ms doubling to 1000 ms, reset after 3000 ms):
#  7. kill -9 the hub: it comes back with a new pid ("restart #1 in 100 ms") and opens its log;
#     killed again at once (far below the stable uptime), the delay grows ("restart #2 in 200 ms")
#  8. the sampler (no Uno) keeps being restarted: its first 4 delays strictly increase and none
#     passes the 1000 ms cap, which it reaches
#  9. a pending restart doesn't block the loop: right after the sampler starts a 1000 ms wait,
#     kill -9 the hub; its death must be logged within 500 ms of the kill. Both times come from
#     the same clock (the test's `date` vs the log's own timestamps), so how fast the test reacts
#     doesn't count. Correct code takes a few ms; a sleep in the loop takes about 1000 ms.
# 10. SIGTERM during the sampler's 1000 ms wait: nothing is started after the SIGTERM, the
#     pending restart is cancelled, the supervisor exits 0 within 2 s and no child is left. If
#     the SIGTERM landed after the wait was over (a very slow machine), the cancel check is
#     reported as not checked instead of failing.
# 11. a child that can't be exec'd is retried with backoff: the binaries are copied to a temp
#     bin/ with sampler not executable. execv fails (EACCES), the child exits 127 ("exec
#     failed"), and it is retried with growing delays while pumpd and the hub keep running. Once
#     sampler is executable again, the next attempt runs it.
# Start order (first start only; readiness from /proc/net/unix):
# 12. in a DIR with spaces and brackets, the supervisor's own lines come in this order: started
#     pumpd, "pumpd.sock ready", started hub, "hub.sock ready", started sampler, started plantweb;
#     pumpd's
#     "listening on DIR/pumpd.sock" and the hub's first line are there too. The hub only starts
#     if the supervisor found the exact path string pumpd bound, so this also checks the lookup.
#     A child's own lines are NOT ordered against "ready": pumpd writes "listening on" after
#     listen(), so the supervisor can see the socket listening before that line reaches it
#     through the pipe (seen once under valgrind). Check 13 shows the hub waits for listen().
# 13. a stale pumpd.sock (left by a pumpd killed with -9) doesn't start the hub early: pumpd is
#     a stand-in that waits 1.5 s, then execs the real pumpd. The hub starts at least 1.4 s after
#     pumpd started, so not on the stale socket, and the real pumpd logs that it listens.
# 14. pumpd never creates its socket (a stand-in that prints "tick N" every 200 ms and beats on
#     fd 3, so the heartbeat watchdog leaves it alone): after the -t start wait
#     (CFG_TEST_START_WAIT_MS, 1000 ms) the timeout is logged once, the hub and sampler never
#     start, the supervisor stays up and keeps relaying ticks (not blocked).
# 15. SIGTERM while the hub's first start still waits for pumpd.sock (same stand-in, before the
#     timeout): the hub and sampler are logged as never started, nothing is started after the
#     SIGTERM, the supervisor exits 0 within 2 s and no child is left.
# Heartbeat watchdog, with -t (TEST ONLY: 2000 ms without a heartbeat, 4000 ms before the first):
# 16. SIGSTOP the hub: logged "hub HUNG (no heartbeat for N ms) -> SIGKILL; last heartbeat N ms
#     ago: hub pid=<its pid> ..." with N from 2000 to 2500, killed by SIGKILL and restarted within
#     2000 + 1000 ms of the SIGSTOP; the new hub isn't killed. No heartbeat line reaches the
#     stderr log, and while the sampler keeps being restarted the supervisor never holds more than
#     2 pipe write ends: the stderr and heartbeat write ends of a child being started, until fork
#     returns (a write end left open would add one per start). Not a count of all pipes: under
#     valgrind a slow fork is often caught in the middle of a restart (seen: 7 and 8 pipes).
# 17. a sampler that never writes a heartbeat (stand-in) is killed after the 4000 ms startup
#     timeout ("no heartbeat since it started", N from 4000 to 4500), not after 2000 ms
# 18. a slow sampler that first beats after 3 s (past the 2000 ms steady timeout, inside the
#     startup one), then every 0.5 s, is not killed
# Soak log DIR/plant.log (-t: a status round every 1000 ms):
# 19. in a DIR with a space: the first line is "kind=start pid=<supervisor> backend=sim
#     test_timings=1 rev=<the commit built> dir=<DIR>" (and run 1, without -t, logged
#     test_timings=0); at least 3 status lines each for pumpd, hub and the supervisor, in format,
#     rss_kb > 0, the hub's hb= is its own heartbeat, mono_ms about 1000 apart; kill -9 the hub:
#     kind=exit (signal:9, restart_in_ms) and kind=restart lines; SIGSTOP the new hub: kind=hung
#     with its last heartbeat, then kind=exit with hung=1
# 20. plant.log a symlink to /dev/full (every write fails): one stderr line, and the supervisor
#     keeps supervising (children up, exit 0 on SIGTERM)
# 21. a data dir that doesn't exist yet: the supervisor creates it, and plant.log gets the start
#     line and status rounds (it is opened before pumpd, which would create the dir later)
# plantweb as a supervised child (-t):
# 22. it starts, serves the page, whose process rows (from plant.log) show pumpd and hub running;
#     at least 2 kind=status lines for it with its own heartbeat after hb=; kill -9: kind=exit
#     (signal:9) and kind=restart lines, a new pid that serves the page again; SIGTERM: exit 0
# Every wait is bounded, so a broken supervisor fails the test instead of hanging it.
set -eu
BIN=${BIN:?BIN not set}
RUNNER=${RUNNER:-}
root=$(mktemp -d "${TMPDIR:-/tmp}/plant-sup-XXXXXX")
d="$root/d"; mkdir -p "$d"
log="$root/supervisor.err"
# plantweb's port: each supervisor run below gets its own (--web-port), never the real 8370
wbase=$(( 30000 + $$ % 10000 ))
sup=""; sups=""; kids=""
# Restarted children have pids we never saw: kill each supervisor's children, then the rest.
cleanup() {
    for s in $sups; do pkill -9 -P "$s" 2>/dev/null || true; done
    for p in $sups $kids; do kill -CONT "$p" 2>/dev/null || true; kill -9 "$p" 2>/dev/null || true; done
    rm -rf "$root"
}
trap cleanup EXIT
fail() { echo "FAIL: $*"; echo "--- $log"; tail -n 30 "$log"; exit 1; }
wait_until() { n=$(( $1 * 20 )); shift; while ! eval "$1"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.05; done; }
alive() { kill -0 "$1" 2>/dev/null; }
# pid of a child, from the supervisor's "started NAME pid N" line
child_pid() { sed -n "s/.*\[supervisor\] started $1 pid \([0-9]*\)\$/\1/p" "$log" | tail -n 1; }

$RUNNER "$BIN/supervisor" -d "$d" --sim --web-port $((wbase + 1)) 2>"$log" &
sup=$!; sups="$sups $sup"
wait_until 10 '[ -S "$d/pumpd.sock" ] && [ -S "$d/hub.sock" ]' || fail "pumpd and hub did not start"
wait_until 5 'grep -q "\[supervisor\] started plantweb pid" "$log"' || fail "plantweb did not start"
pp=$(child_pid pumpd); hp=$(child_pid hub); sp=$(child_pid sampler); wp=$(child_pid plantweb)
kids="$pp $hp $sp $wp"
[ -n "$pp" ] && [ -n "$hp" ] && [ -n "$sp" ] && [ -n "$wp" ] || fail "missing 'started NAME pid N' lines"
sleep 0.5
alive "$pp" || fail "pumpd (pid $pp) is not running"
alive "$hp" || fail "hub (pid $hp) is not running"
alive "$wp" || fail "plantweb (pid $wp) is not running"
alive "$sup" || fail "supervisor is not running"
code() { curl -s -o /dev/null -w '%{http_code}' -m 10 "http://127.0.0.1:$1/" || true; }
wait_until 10 '[ "$(code $((wbase + 1)))" = 200 ]' || fail "plantweb on port $((wbase + 1)): HTTP $(code $((wbase + 1)))"
echo "1. pumpd, hub and plantweb running under the supervisor, page served on --web-port: PASS"

stamp='[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3}'
bad=$(grep -Evc "^$stamp \[(supervisor|pumpd|hub|sampler|plantweb)\] " "$log" || true)
[ "$bad" -eq 0 ] || fail "$bad line(s) without the '<time> [name] ' prefix"
grep -Eq "^$stamp \[pumpd\] pumpd: pid $pp," "$log" || fail "pumpd's own stderr not relayed"
grep -Eq "^$stamp \[hub\] hub: log " "$log" || fail "hub's own stderr not relayed"
echo "2. every line has the timestamp and name prefix, children's lines relayed: PASS"

for p in "$pp" "$hp" "$wp"; do
    sfds=0
    for f in /proc/"$p"/fd/*; do
        n=${f##*/}
        [ "$n" -gt 2 ] || continue
        t=$(readlink "$f" 2>/dev/null || true)
        if [ "$n" -eq 3 ]; then # the heartbeat pipe the supervisor passes on purpose
            case $t in pipe:*) continue ;; *) fail "pid $p fd 3 -> $t, expected the heartbeat pipe" ;; esac
        fi
        case $t in
        *signalfd*) # plantweb has one of its own; any other is the supervisor's, leaked
            sfds=$((sfds + 1))
            [ "$p" = "$wp" ] && [ "$sfds" -eq 1 ] || fail "pid $p holds fd $n -> $t (leaked from the supervisor)" ;;
        pipe:*) fail "pid $p holds fd $n -> $t (leaked from the supervisor)" ;;
        esac
    done
    [ -e /proc/"$p"/fd/3 ] || fail "pid $p has no fd 3 (heartbeat pipe not passed)"
done
echo "3. no supervisor fds leaked into pumpd, hub or plantweb; fd 3 is their heartbeat pipe: PASS"

if wait_until 5 'grep -q "\[supervisor\] sampler (pid $sp) exited" "$log"'; then
    grep -q "\[supervisor\] sampler (pid $sp) exited 3 (EXIT_DEVICE)" "$log" ||
        fail "sampler exit not logged as 'exited 3 (EXIT_DEVICE)'"
    own=$(grep -n '\[sampler\] sampler: open ' "$log" | head -n 1 | cut -d: -f1)
    ex=$(grep -n "\[supervisor\] sampler (pid $sp) exited" "$log" | head -n 1 | cut -d: -f1)
    [ -n "$own" ] && [ "$own" -lt "$ex" ] || fail "sampler's own error line missing, or after its exit line"
    alive "$sup" && alive "$pp" && alive "$hp" || fail "the sampler exiting stopped something else"
    echo "4. sampler (no Uno) exit logged after its own error line, others still up: PASS"
elif alive "$sp"; then
    echo "4. sampler still running (a Uno attached?): child exit logging NOT checked: SKIP"
else
    fail "sampler (pid $sp) is gone but the supervisor didn't log its exit"
fi

kill -TERM "$sup"
wait_until 5 '! alive "$sup"' || fail "supervisor still running 5 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "supervisor exited $rc after SIGTERM"
for p in $kids; do alive "$p" && fail "child pid $p still running after the supervisor exited"; done
grep -q "\[supervisor\] pumpd (pid $pp) exited 0 (EXIT_OK)" "$log" || fail "pumpd did not exit 0 on SIGTERM"
grep -q "\[supervisor\] hub (pid $hp) exited 0 (EXIT_OK)" "$log" || fail "hub did not exit 0 on SIGTERM"
grep -q "\[supervisor\] plantweb (pid $wp) exited 0 (EXIT_OK)" "$log" || fail "plantweb did not exit 0 on SIGTERM"
grep -Eq "still running: SIGKILL|killed by signal 9" "$log" && fail "a child had to be SIGKILLed"
[ "$(cat "$d/pump.sim")" = "0" ] || fail "relay file not OFF: $(cat "$d/pump.sim")"
echo "5. SIGTERM: children stopped cleanly, supervisor exit 0, relay OFF: PASS"
grace_ms=3000 # CFG_STOP_GRACE_MS
d2="$root/d2"; mkdir -p "$d2"
log="$root/supervisor2.err"   # child_pid and fail() use $log
$RUNNER "$BIN/supervisor" -d "$d2" --sim --web-port $((wbase + 2)) 2>"$log" &
sup=$!; sups="$sups $sup"
wait_until 10 '[ -S "$d2/pumpd.sock" ] && [ -S "$d2/hub.sock" ]' || fail "second run: pumpd and hub did not start"
pp=$(child_pid pumpd); hp=$(child_pid hub); sp=$(child_pid sampler)
kids="$kids $pp $hp $sp"
[ -n "$pp" ] && [ -n "$hp" ] || fail "second run: missing 'started NAME pid N' lines"
kill -STOP "$hp"
t0=$(date +%s%N)
kill -TERM "$sup"
wait_until $(( grace_ms / 1000 + 2 )) '! alive "$sup"' || fail "supervisor still running $(( grace_ms / 1000 + 2 )) s after SIGTERM with the hub frozen"
ms=$(( ($(date +%s%N) - t0) / 1000000 ))
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "supervisor exited $rc after SIGKILLing the hub"
[ "$ms" -ge $(( grace_ms - 100 )) ] || fail "supervisor finished after $ms ms: the hub was killed before the grace period"
grep -q "\[supervisor\] hub (pid $hp) still running: SIGKILL" "$log" || fail "no 'hub still running: SIGKILL' line"
grep -q "\[supervisor\] hub (pid $hp) killed by signal 9 (SIGKILL)" "$log" || fail "hub not logged as killed by SIGKILL"
grep -q "\[supervisor\] pumpd (pid $pp) exited 0 (EXIT_OK)" "$log" || fail "pumpd did not exit 0 on SIGTERM"
for p in "$pp" "$hp" "$sp"; do alive "$p" && fail "child pid $p still running after the supervisor exited"; done
echo "6. frozen hub SIGKILLed after the grace period, supervisor exit 0 after $ms ms: PASS"
min_ms=100 # CFG_TEST_BACKOFF_MIN_MS (-t)
d3="$root/d3"; mkdir -p "$d3"
log="$root/supervisor3.err"
$RUNNER "$BIN/supervisor" -t -d "$d3" --sim --web-port $((wbase + 3)) 2>"$log" &
sup=$!; sups="$sups $sup"
wait_until 10 '[ -S "$d3/pumpd.sock" ] && [ -S "$d3/hub.sock" ]' || fail "restart run: pumpd and hub did not start"
grep -q "TEST TIMINGS (-t)" "$log" || fail "-t did not log its TEST TIMINGS line"
# the delay logged for restart #N of the hub that had pid P
hub_delay() { sed -n "s/.*\[supervisor\] hub (pid $1) killed by signal 9 (SIGKILL); restart #$2 in \([0-9]*\) ms\$/\1/p" "$log"; }
hub_logs() { grep -c "\[hub\] hub: log " "$log" || true; }
# a "hub: log" line after the line that started hub pid $1, so that hub really opened its log
opened_log() { awk -v s="[supervisor] started hub pid $1" 'index($0, s) { on = 1 } on && /\[hub\] hub: log / { f = 1 } END { exit !f }' "$log"; }
h1=$(child_pid hub); kids="$kids $h1"
wait_until 5 '[ "$(hub_logs)" -ge 1 ]' || fail "restart run: hub did not open its log"
kill -9 "$h1"
wait_until 5 '[ -n "$(hub_delay "$h1" 1)" ]' || fail "hub kill -9 not logged as '... restart #1 in N ms'"
d1=$(hub_delay "$h1" 1)
[ "$d1" -eq "$min_ms" ] || fail "first hub restart delay $d1 ms, expected $min_ms"
wait_until 5 '[ "$(child_pid hub)" != "$h1" ]' || fail "hub not restarted after kill -9"
h2=$(child_pid hub); kids="$kids $h2"
alive "$h2" || fail "restarted hub (pid $h2) not running"
kill -9 "$h2" # at once: far below the stable uptime, so the delay must grow
wait_until 5 '[ -n "$(hub_delay "$h2" 2)" ]' || fail "second hub kill not logged as '... restart #2 in N ms'"
d2=$(hub_delay "$h2" 2)
[ "$d2" -gt "$d1" ] || fail "hub restart delay did not grow: $d1 ms, then $d2 ms"
wait_until 5 '[ "$(child_pid hub)" != "$h2" ]' || fail "hub not restarted after the second kill -9"
h3=$(child_pid hub); kids="$kids $h3"
wait_until 5 'opened_log "$h3"' || fail "restarted hub (pid $h3) did not open its log"
alive "$h3" || fail "hub (pid $h3) not running after its second restart"
echo "7. kill -9 hub: back as pid $h2 (restart #1 in $d1 ms); killed again at once: back as pid $h3 (restart #2 in $d2 ms): PASS"

max_ms=1000 # CFG_TEST_BACKOFF_MAX_MS (-t)
# sampler restart delays, in order
sampler_delays() { sed -n 's/.*\[supervisor\] sampler (pid [0-9]*) exited .*; restart #[0-9]* in \([0-9]*\) ms$/\1/p' "$log"; }
wait_until 10 'sampler_delays | grep -qx "$max_ms"' || fail "sampler delays never reached the $max_ms ms cap: $(sampler_delays | tr '\n' ' ')"
first4=$(sampler_delays | head -n 4 | tr '\n' ' ')
set -- $first4
[ $# -eq 4 ] && [ "$1" -lt "$2" ] && [ "$2" -lt "$3" ] && [ "$3" -lt "$4" ] || fail "sampler's first 4 delays don't increase: $first4"
for v in $(sampler_delays); do [ "$v" -le "$max_ms" ] || fail "sampler delay $v ms above the $max_ms ms cap"; done
echo "8. sampler restarted $(sampler_delays | wc -l) times, delays $(sampler_delays | head -n 6 | tr '\n' ' ')ms (capped at $max_ms): PASS"

# epoch ms of a log line's timestamp (same clock as `date +%s%3N`)
line_ms() { date -d "$(printf '%s' "$1" | cut -c1-23)" +%s%3N; }
fast_wait() { n=$(( $1 * 100 )); shift; while ! eval "$1"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.01; done; }
caps() { grep -c "\[supervisor\] sampler (pid [0-9]*) exited .*; restart #[0-9]* in $max_ms ms" "$log" || true; }

seen=$(caps) # not "n": wait_until and fast_wait count down in n
fast_wait 5 '[ "$(caps)" -gt "$seen" ]' || fail "no new sampler 1000 ms wait"
wait_line=$(grep "in $max_ms ms\$" "$log" | grep '\[supervisor\] sampler' | tail -n 1)
hk=$(child_pid hub); kids="$kids $hk"
t_kill=$(date +%s%3N)
kill -9 "$hk"
wait_until 5 'grep -q "\[supervisor\] hub (pid $hk) killed by signal 9" "$log"' || fail "hub (pid $hk) kill -9 never logged"
t_seen=$(line_ms "$(grep "\[supervisor\] hub (pid $hk) killed by signal 9" "$log")")
react=$(( t_kill - $(line_ms "$wait_line") ))
detect=$(( t_seen - t_kill ))
[ "$detect" -lt 500 ] || fail "hub death logged $detect ms after kill -9 (limit 500) while the sampler waited: the loop is blocked"
echo "9. hub killed ${react} ms into the sampler's $max_ms ms wait; its death logged ${detect} ms after the kill (limit 500): PASS"

seen=$(caps) # not "n": wait_until and fast_wait count down in n
fast_wait 5 '[ "$(caps)" -gt "$seen" ]' || fail "no new sampler 1000 ms wait before SIGTERM"
kill -TERM "$sup"
wait_until 2 '! alive "$sup"' || fail "restart run: supervisor still running 2 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "restart run: supervisor exited $rc"
wait_line=$(grep "in $max_ms ms\$" "$log" | grep '\[supervisor\] sampler' | tail -n 1)
term_line=$(grep '\[supervisor\] SIGTERM: ' "$log")
[ -n "$term_line" ] || fail "no SIGTERM line"
awk 'index($0, "[supervisor] SIGTERM: ") { on = 1; next } on && /\[supervisor\] started / { bad = 1 } END { exit bad }' "$log" ||
    fail "a child was started after SIGTERM"
pkill -0 -P "$sup" 2>/dev/null && fail "children of the supervisor still running"
into=$(( $(line_ms "$term_line") - $(line_ms "$wait_line") ))
if [ "$into" -lt $(( max_ms - 50 )) ]; then
    grep -q "\[supervisor\] sampler: pending restart cancelled (stopping)" "$log" || fail "pending sampler restart not cancelled"
    echo "10. SIGTERM ${into} ms into the sampler's $max_ms ms wait: restart cancelled, nothing started, exit 0: PASS"
else
    echo "10. SIGTERM came ${into} ms into the $max_ms ms wait (too late to land in it): cancel NOT checked; nothing started after SIGTERM, exit 0: PASS"
fi
bin="$root/bin"; mkdir -p "$bin"
cp "$BIN/supervisor" "$BIN/pumpd" "$BIN/hub" "$BIN/sampler" "$BIN/plantweb" "$bin/"
chmod a-x "$bin/sampler"
d4="$root/d4"; mkdir -p "$d4"
log="$root/supervisor4.err"
$RUNNER "$bin/supervisor" -t -d "$d4" --sim --web-port $((wbase + 4)) 2>"$log" &
sup=$!; sups="$sups $sup"
execfail() { grep -c "\[supervisor\] sampler (pid [0-9]*) exited 127 (exec failed); restart #" "$log" || true; }
wait_until 10 '[ "$(execfail)" -ge 3 ]' || fail "sampler exec failure not retried 3 times"
grep -q "\[sampler\] exec $bin/sampler: Permission denied" "$log" || fail "the child's exec error was not relayed"
ed=$(sed -n 's/.*\[supervisor\] sampler (pid [0-9]*) exited 127 (exec failed); restart #[0-9]* in \([0-9]*\) ms$/\1/p' "$log" | head -n 3 | tr '\n' ' ')
set -- $ed
[ "$1" -lt "$2" ] && [ "$2" -lt "$3" ] || fail "exec-failure retry delays don't grow: $ed"
pp=$(child_pid pumpd); hp=$(child_pid hub); kids="$kids $pp $hp"
alive "$pp" && alive "$hp" && alive "$sup" || fail "a failing sampler took something else down"
chmod a+x "$bin/sampler"
wait_until 5 'grep -q "\[sampler\] sampler: open " "$log"' || fail "sampler not run after it became executable again"
kill -TERM "$sup"
wait_until 2 '! alive "$sup"' || fail "exec-failure run: supervisor still running 2 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "exec-failure run: supervisor exited $rc"
echo "11. sampler not executable: exit 127, retried after ${ed}ms, others still up; ran once executable again: PASS"

d5="$root/d 5 [order]"; mkdir -p "$d5"
log="$root/supervisor5.err"
$RUNNER "$BIN/supervisor" -t -d "$d5" --sim --web-port $((wbase + 5)) 2>"$log" &
sup=$!; sups="$sups $sup"
wait_until 10 'grep -q "\[supervisor\] started plantweb pid" "$log"' || fail "order run: plantweb never started"
# line number of the first line containing $1 (fixed string); empty if none
at() { grep -nF -- "$1" "$log" | head -n 1 | cut -d: -f1; }
l1=$(at "[supervisor] started pumpd pid")
l2=$(at "[pumpd] pumpd: pid $(child_pid pumpd), ")
l2b=$(at "listening on $d5/pumpd.sock")
l3=$(at "[supervisor] pumpd.sock ready after ")
l4=$(at "[supervisor] started hub pid")
l5=$(at "[hub] hub: log $d5/")
l6=$(at "[supervisor] hub.sock ready after ")
l7=$(at "[supervisor] started sampler pid")
l8=$(at "[supervisor] started plantweb pid")
for v in "$l1" "$l2" "$l2b" "$l3" "$l4" "$l5" "$l6" "$l7" "$l8"; do
    [ -n "$v" ] || fail "order run: an expected line is missing (started/listening/ready)"
done
[ "$l2" -eq "$l2b" ] || fail "order run: pumpd's start line doesn't say it listens on $d5/pumpd.sock"
# only the supervisor's own lines are ordered (see the header): pumpd and hub lines are relayed
# through pipes and may be printed after the supervisor saw their socket
[ "$l1" -lt "$l2" ] && [ "$l1" -lt "$l3" ] && [ "$l3" -lt "$l4" ] && [ "$l4" -lt "$l5" ] &&
    [ "$l4" -lt "$l6" ] && [ "$l6" -lt "$l7" ] && [ "$l7" -lt "$l8" ] ||
    fail "order run: out of order (lines $l1 $l2 $l3 $l4 $l5 $l6 $l7 $l8)"
[ "$(grep -c '\[supervisor\] started hub pid' "$log")" -eq 1 ] || fail "order run: hub started more than once"
w1=$(sed -n 's/.*\[supervisor\] pumpd\.sock ready after \([0-9]*\) ms; starting hub$/\1/p' "$log")
w2=$(sed -n 's/.*\[supervisor\] hub\.sock ready after \([0-9]*\) ms; starting sampler$/\1/p' "$log")
pp=$(child_pid pumpd); hp=$(child_pid hub); kids="$kids $pp $hp"
kill -TERM "$sup"
wait_until 5 '! alive "$sup"' || fail "order run: supervisor still running 5 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "order run: supervisor exited $rc"
echo "12. in \"$d5\": pumpd listening -> hub started (waited ${w1} ms) -> hub.sock bound -> sampler started (waited ${w2} ms) -> plantweb started: PASS"

real=$(cd "$BIN" && pwd)
d6="$root/d6"; mkdir -p "$d6"
"$real/pumpd" --sim -d "$d6" 2>/dev/null &
p0=$!; kids="$kids $p0"
wait_until 5 '[ -S "$d6/pumpd.sock" ]' || fail "stale run: the first pumpd never bound its socket"
kill -9 "$p0"; wait "$p0" 2>/dev/null || true
[ -S "$d6/pumpd.sock" ] || fail "stale run: no stale pumpd.sock left after kill -9"
bin6="$root/bin6"; mkdir -p "$bin6"
cp "$BIN/supervisor" "$BIN/hub" "$BIN/sampler" "$BIN/plantweb" "$bin6/"
printf '#!/bin/sh\nsleep 1.5\nexec "%s/pumpd" "$@"\n' "$real" >"$bin6/pumpd"; chmod +x "$bin6/pumpd"
log="$root/supervisor6.err"
$RUNNER "$bin6/supervisor" -t -d "$d6" --sim --web-port $((wbase + 6)) 2>"$log" &
sup=$!; sups="$sups $sup"
wait_until 10 'grep -q "\[supervisor\] started hub pid" "$log"' || fail "stale run: hub never started"
wait_until 5 '[ -n "$(at "listening on $d6/pumpd.sock")" ]' || fail "stale run: the real pumpd never logged that it listens"
# Not line order (pumpd's line is relayed through a pipe, see check 12): the stand-in only execs
# pumpd after 1.5 s, so a hub started earlier was started on the stale socket.
early=$(( $(line_ms "$(grep -F '[supervisor] started hub pid' "$log")") - $(line_ms "$(grep -F '[supervisor] started pumpd pid' "$log")") ))
[ "$early" -ge 1400 ] || fail "stale run: hub started ${early} ms after pumpd (stand-in waits 1500 ms)"
pp=$(child_pid pumpd); hp=$(child_pid hub); kids="$kids $pp $hp"
kill -TERM "$sup"
wait_until 5 '! alive "$sup"' || fail "stale run: supervisor still running 5 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "stale run: supervisor exited $rc"
echo "13. stale pumpd.sock: hub started ${early} ms after pumpd (stand-in waits 1500 ms), not on the stale socket: PASS"

start_wait_ms=1000 # CFG_TEST_START_WAIT_MS (-t)
bin7="$root/bin7"; mkdir -p "$bin7"
cp "$BIN/supervisor" "$BIN/hub" "$BIN/sampler" "$BIN/plantweb" "$bin7/"
# alive (it writes heartbeats on fd 3, the --heartbeat-fd the supervisor passes) but never binds
printf '#!/bin/sh\ni=0\nwhile :; do i=$((i + 1)); echo "tick $i" >&2; echo "pumpd tick $i" >&3; sleep 0.2; done\n' >"$bin7/pumpd"
chmod +x "$bin7/pumpd"
d7="$root/d7"; mkdir -p "$d7"
log="$root/supervisor7.err"
$RUNNER "$bin7/supervisor" -t -d "$d7" --sim --web-port $((wbase + 7)) 2>"$log" &
sup=$!; sups="$sups $sup"
timeout_line() { grep -F "[supervisor] $d7/pumpd.sock not ready after " "$log" || true; }
wait_until 5 '[ -n "$(timeout_line)" ]' || fail "missing-socket run: no 'not ready' line"
waited=$(timeout_line | sed -n 's/.* not ready after \([0-9]*\) ms: hub not started; still waiting$/\1/p')
[ -n "$waited" ] || fail "missing-socket run: 'not ready' line not as expected: $(timeout_line)"
[ "$waited" -ge "$start_wait_ms" ] || fail "missing-socket run: timeout logged after $waited ms (< $start_wait_ms)"
ticks_after() { awk 'index($0, "pumpd.sock not ready after ") { on = 1; next } on && /\[pumpd\] tick / { n++ } END { print n + 0 }' "$log"; }
wait_until 3 '[ "$(ticks_after)" -ge 5 ]' || fail "missing-socket run: pumpd's ticks not relayed after the timeout (loop blocked?)"
alive "$sup" || fail "missing-socket run: supervisor exited after the timeout"
[ "$(timeout_line | wc -l)" -eq 1 ] || fail "missing-socket run: timeout logged more than once"
grep -Eq "\[supervisor\] started (hub|sampler) pid" "$log" && fail "missing-socket run: hub or sampler started without pumpd.sock"
kill -TERM "$sup"
wait_until 5 '! alive "$sup"' || fail "missing-socket run: supervisor still running 5 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "missing-socket run: supervisor exited $rc"
echo "14. pumpd.sock never appears: timeout logged once after ${waited} ms, $(ticks_after) ticks relayed after it, hub and sampler never started, exit 0: PASS"

d8="$root/d8"; mkdir -p "$d8"
log="$root/supervisor8.err"
$RUNNER "$bin7/supervisor" -t -d "$d8" --sim --web-port $((wbase + 8)) 2>"$log" &
sup=$!; sups="$sups $sup"
wait_until 5 'grep -q "\[pumpd\] tick 2\$" "$log"' || fail "wait-SIGTERM run: stand-in pumpd not running"
pp=$(child_pid pumpd); kids="$kids $pp"
kill -TERM "$sup"
wait_until 2 '! alive "$sup"' || fail "wait-SIGTERM run: supervisor still running 2 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "wait-SIGTERM run: supervisor exited $rc"
grep -q "\[supervisor\] SIGTERM: " "$log" || fail "wait-SIGTERM run: no SIGTERM line"
grep -F "pumpd.sock not ready after " "$log" && fail "wait-SIGTERM run: the SIGTERM came after the timeout; test too slow to check this"
grep -q "\[supervisor\] hub: never started (stopping)" "$log" || fail "wait-SIGTERM run: no 'hub: never started' line"
grep -q "\[supervisor\] sampler: never started (stopping)" "$log" || fail "wait-SIGTERM run: no 'sampler: never started' line"
grep -Eq "\[supervisor\] started (hub|sampler) pid" "$log" && fail "wait-SIGTERM run: hub or sampler was started"
awk 'index($0, "[supervisor] SIGTERM: ") { on = 1; next } on && /\[supervisor\] started / { bad = 1 } END { exit bad }' "$log" ||
    fail "wait-SIGTERM run: a child was started after SIGTERM"
alive "$pp" && fail "wait-SIGTERM run: pumpd (pid $pp) still running"
echo "15. SIGTERM during the start wait: hub and sampler never started, nothing started after it, exit 0: PASS"

hb_timeout=2000 # CFG_TEST_HEARTBEAT_TIMEOUT_MS (-t)
d9="$root/d9"; mkdir -p "$d9"
log="$root/supervisor9.err"
$RUNNER "$BIN/supervisor" -t -d "$d9" --sim --web-port $((wbase + 9)) 2>"$log" &
sup=$!; sups="$sups $sup"
# pipe write ends the supervisor holds (O_WRONLY in /proc/PID/fdinfo flags, octal; below fd
# 1000: valgrind keeps its own pipes up there)
sup_writers() {
    n=0
    for f in /proc/"$sup"/fd/*; do
        i=${f##*/}; [ "$i" -lt 1000 ] || continue
        case $(readlink "$f" 2>/dev/null) in pipe:*) ;; *) continue ;; esac
        case $(sed -n 's/^flags:[[:space:]]*//p' /proc/"$sup"/fdinfo/"$i" 2>/dev/null) in *[15]) n=$((n + 1)) ;; esac
    done
    echo $n
}
max_writers=0
note_pipes() { p=$(sup_writers); [ "$p" -gt "$max_writers" ] && max_writers=$p; return 0; }
wait_until 10 'grep -q "\[hub\] hub: log " "$log"' || fail "watchdog run: hub did not start"
hs=$(child_pid hub); kids="$kids $hs"
sleep 1.5 # the hub's first heartbeats
note_pipes
t_stop=$(date +%s%3N)
kill -STOP "$hs"
wait_until 6 'note_pipes; grep -q "\[supervisor\] hub HUNG" "$log"' || fail "SIGSTOPped hub not logged as HUNG"
hung=$(grep "\[supervisor\] hub HUNG" "$log" | head -n 1)
case $hung in
*"-> SIGKILL; last heartbeat "*" ms ago: hub pid=$hs received="*) ;;
*) fail "HUNG line without the hub's last heartbeat: $hung" ;;
esac
silent=$(printf '%s\n' "$hung" | sed -n 's/.* HUNG (no heartbeat for \([0-9]*\) ms).*/\1/p')
[ "$silent" -ge "$hb_timeout" ] && [ "$silent" -lt $((hb_timeout + 500)) ] ||
    fail "hub killed after $silent ms without a heartbeat (expected $hb_timeout to $((hb_timeout + 500)))"
wait_until 5 'note_pipes; [ "$(child_pid hub)" != "$hs" ]' || fail "hub not restarted after being killed as HUNG"
grep -q "\[supervisor\] hub (pid $hs) killed by signal 9 (SIGKILL); restart #1 in " "$log" || fail "HUNG hub's SIGKILL not logged as an exit with a restart"
back=$(( $(line_ms "$(grep "\[supervisor\] started hub pid $(child_pid hub)" "$log")") - t_stop ))
[ "$back" -le $((hb_timeout + 1000)) ] || fail "hub back $back ms after SIGSTOP (limit $((hb_timeout + 1000)))"
h2=$(child_pid hub); kids="$kids $h2"
for i in 1 2 3 4 5 6; do note_pipes; sleep 0.5; done
alive "$h2" || fail "restarted hub (pid $h2) not running"
[ "$(grep -c "\[supervisor\] hub HUNG" "$log")" -eq 1 ] || fail "the restarted hub was killed as HUNG too"
grep -Eq "\[(pumpd|hub|sampler)\] (pumpd|hub|sampler) pid=[0-9]+ " "$log" && fail "a heartbeat line leaked into the stderr log"
[ "$max_writers" -le 2 ] || fail "supervisor held $max_writers pipe write ends (at most 2, during a start): a write end leaks"
kill -TERM "$sup"
wait_until 5 '! alive "$sup"' || fail "watchdog run: supervisor still running 5 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "watchdog run: supervisor exited $rc"
echo "16. SIGSTOPped hub: HUNG after ${silent} ms without a heartbeat, back ${back} ms after the SIGSTOP; no heartbeat in the log; at most $max_writers pipe write ends held: PASS"

hb_startup=4000 # CFG_TEST_HEARTBEAT_STARTUP_MS (-t)
bin10="$root/bin10"; mkdir -p "$bin10"
cp "$BIN/supervisor" "$BIN/pumpd" "$BIN/hub" "$BIN/plantweb" "$bin10/"
printf '#!/bin/sh\nexec sleep 1000\n' >"$bin10/sampler"; chmod +x "$bin10/sampler"
d10="$root/d10"; mkdir -p "$d10"
log="$root/supervisor10.err"
$RUNNER "$bin10/supervisor" -t -d "$d10" --sim --web-port $((wbase + 10)) 2>"$log" &
sup=$!; sups="$sups $sup"
wait_until 5 'grep -q "\[supervisor\] started sampler pid" "$log"' || fail "never-beats run: sampler not started"
s1=$(child_pid sampler); kids="$kids $s1"
wait_until 7 'grep -q "\[supervisor\] sampler HUNG" "$log"' || fail "a sampler that never beats was not killed"
hung=$(grep "\[supervisor\] sampler HUNG" "$log" | head -n 1)
case $hung in *"-> SIGKILL; no heartbeat since it started") ;; *) fail "unexpected HUNG line: $hung" ;; esac
silent=$(printf '%s\n' "$hung" | sed -n 's/.* HUNG (no heartbeat for \([0-9]*\) ms).*/\1/p')
[ "$silent" -ge "$hb_startup" ] && [ "$silent" -lt $((hb_startup + 500)) ] ||
    fail "never-beating sampler killed after $silent ms (expected the $hb_startup ms startup timeout, not $hb_timeout)"
alive "$s1" && fail "sampler (pid $s1) still running after HUNG"
grep -Eq "\[supervisor\] (pumpd|hub) HUNG" "$log" && fail "pumpd or hub killed as HUNG in the never-beats run"
kill -TERM "$sup"
wait_until 5 '! alive "$sup"' || fail "never-beats run: supervisor still running 5 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "never-beats run: supervisor exited $rc"
echo "17. sampler that never beats: killed after ${silent} ms (startup timeout $hb_startup, not $hb_timeout): PASS"

printf '#!/bin/sh\nsleep 3\nwhile :; do echo "sampler slow" >&3; sleep 0.5; done\n' >"$bin10/sampler"
d11="$root/d11"; mkdir -p "$d11"
log="$root/supervisor11.err"
$RUNNER "$bin10/supervisor" -t -d "$d11" --sim --web-port $((wbase + 11)) 2>"$log" &
sup=$!; sups="$sups $sup"
wait_until 5 'grep -q "\[supervisor\] started sampler pid" "$log"' || fail "slow-start run: sampler not started"
s1=$(child_pid sampler); kids="$kids $s1"
sleep 6.5 # past the startup timeout and three steady timeouts after the first beat
grep -q "\[supervisor\] sampler HUNG" "$log" && fail "slow sampler (first beat after 3 s) killed as HUNG: $(grep 'sampler HUNG' "$log")"
alive "$s1" || fail "slow sampler (pid $s1) not running"
[ "$(child_pid sampler)" = "$s1" ] || fail "slow sampler was restarted"
kill -TERM "$sup"
wait_until 5 '! alive "$sup"' || fail "slow-start run: supervisor still running 5 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "slow-start run: supervisor exited $rc"
echo "18. sampler that first beats after 3 s: not killed (startup timeout $hb_startup ms applies until then): PASS"

# the commit this tree is (the Makefile bakes it in); "unknown" without git
want_rev=$( (git rev-parse --short HEAD) 2>/dev/null || echo unknown)
grep -q "kind=start pid=[0-9]* backend=sim test_timings=0 rev=$want_rev dir=$d\$" "$d/plant.log" ||
    fail "run without -t: no 'kind=start ... test_timings=0 rev=$want_rev' line in plant.log"
d12="$root/d 12"; mkdir -p "$d12"
log="$root/supervisor12.err"
soak="$d12/plant.log"
$RUNNER "$BIN/supervisor" -t -d "$d12" --sim --web-port $((wbase + 12)) 2>"$log" &
sup=$!; sups="$sups $sup"
# status lines for $1; 0 while plant.log doesn't exist yet (grep -c prints nothing then). The
# "|| true": under set -e, grep's exit 1 for no match would end the subshell before the echo.
statuses() { n=$(grep -c "kind=status name=$1 " "$soak" 2>/dev/null) || true; echo "${n:-0}"; }
wait_until 10 '[ "$(statuses supervisor)" -ge 3 ] && [ "$(statuses hub)" -ge 3 ]' || fail "soak run: fewer than 3 status rounds in plant.log"
first=$(head -n 1 "$soak")
case $first in
"t="*" kind=start pid=$sup backend=sim test_timings=1 rev=$want_rev dir=$d12") ;;
*) fail "soak run: first plant.log line is not the start line: $first" ;;
esac
for n in pumpd hub supervisor; do [ "$(statuses $n)" -ge 3 ] || fail "soak run: $(statuses $n) status lines for $n"; done
lead="t=$stamp mono_ms=[0-9]+ kind=status name="
bad=$(grep "kind=status name=\(pumpd\|hub\) " "$soak" | grep -Evc "^${lead}(pumpd|hub) pid=[0-9]+ running=1 up_s=[0-9]+ restarts=[0-9]+ rss_kb=[1-9][0-9]* cpu_ms=[0-9]+ hb_age_ms=-?[0-9]+ hb=" || true)
[ "$bad" -eq 0 ] || fail "soak run: $bad pumpd/hub status line(s) not in format"
bad=$(grep "kind=status name=supervisor " "$soak" | grep -Evc "^${lead}supervisor pid=$sup running=1 up_s=[0-9]+ restarts=0 rss_kb=[1-9][0-9]* cpu_ms=[0-9]+\$" || true)
[ "$bad" -eq 0 ] || fail "soak run: $bad supervisor status line(s) not in format"
hp=$(child_pid hub); kids="$kids $hp"
grep "kind=status name=hub pid=$hp " "$soak" | tail -n 1 | grep -q " hb=hub pid=$hp received=" || fail "soak run: hub status line without its own heartbeat after hb="
gaps=$(grep "kind=status name=supervisor " "$soak" | sed -n 's/.* mono_ms=\([0-9]*\) .*/\1/p' | awk 'NR > 1 { print $1 - prev } { prev = $1 }')
for g in $gaps; do [ "$g" -ge 900 ] && [ "$g" -le 1500 ] || fail "soak run: status rounds $g ms apart (period 1000)"; done
kill -9 "$hp"
wait_until 5 'grep -q "kind=restart name=hub pid=[0-9]* restart=1\$" "$soak"' || fail "soak run: no kind=restart line after kill -9 of the hub"
grep -Eq "kind=exit name=hub pid=$hp up_s=[0-9]+ how=signal:9 hung=0 then=restart_in_ms:[0-9]+\$" "$soak" || fail "soak run: no kind=exit line for the killed hub"
h2=$(child_pid hub); kids="$kids $h2"
sleep 1.5 # its first heartbeats
kill -STOP "$h2"
wait_until 6 'grep -q "kind=hung name=hub pid=$h2 " "$soak"' || fail "soak run: no kind=hung line for the SIGSTOPped hub"
grep "kind=hung name=hub pid=$h2 " "$soak" | grep -Eq "silent_ms=[0-9]+ hb_age_ms=[0-9]+ hb=hub pid=$h2 received=" || fail "soak run: kind=hung line without the hub's last heartbeat"
wait_until 5 'grep -Eq "kind=exit name=hub pid=$h2 .* how=signal:9 hung=1 " "$soak"' || fail "soak run: no kind=exit hung=1 line"
kill -TERM "$sup"
wait_until 5 '! alive "$sup"' || fail "soak run: supervisor still running 5 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "soak run: supervisor exited $rc"
grep -Eq "soak log .*(open|write) failed" "$log" && fail "soak run: a soak log error on stderr: $(grep -E 'soak log .*(open|write) failed' "$log")"
echo "19. plant.log: start line (test_timings=1 rev=$want_rev; 0 without -t), $(statuses supervisor) status rounds, exit/restart after kill -9, hung + exit hung=1 after SIGSTOP: PASS"

d13="$root/d13"; mkdir -p "$d13"
ln -s /dev/full "$d13/plant.log"
log="$root/supervisor13.err"
$RUNNER "$BIN/supervisor" -t -d "$d13" --sim --web-port $((wbase + 13)) 2>"$log" &
sup=$!; sups="$sups $sup"
wait_until 5 'grep -q "soak log .* write failed" "$log"' || fail "/dev/full run: no 'write failed' line on stderr"
sleep 3 # three more status rounds that would fail
errs=$(grep -Ec 'soak log .*(open|write) failed' "$log" || true)
[ "$errs" -eq 1 ] || fail "/dev/full run: the soak log error was reported $errs times"
pp=$(child_pid pumpd); hp=$(child_pid hub); kids="$kids $pp $hp"
alive "$sup" && alive "$pp" && alive "$hp" || fail "/dev/full run: a failing soak log stopped the supervisor or a child"
kill -TERM "$sup"
wait_until 5 '! alive "$sup"' || fail "/dev/full run: supervisor still running 5 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "/dev/full run: supervisor exited $rc"
echo "20. plant.log on /dev/full: one stderr line ($(grep -E 'soak log .*write failed' "$log" | sed 's/.*: write failed: /write failed: /')), supervision went on, exit 0: PASS"

d14="$root/plant data" # not created yet (like ~/plant-data on a fresh Pi)
log="$root/supervisor14.err"
$RUNNER "$BIN/supervisor" -t -d "$d14" --sim --web-port $((wbase + 14)) 2>"$log" &
sup=$!; sups="$sups $sup"
soak="$d14/plant.log"
wait_until 10 '[ "$(statuses supervisor)" -ge 1 ]' ||
    fail "new data dir: no status line in plant.log"
head -n 1 "$d14/plant.log" | grep -q " kind=start pid=$sup " || fail "new data dir: plant.log doesn't start with the start line"
grep -Eq "soak log .*(mkdir|open|write) failed" "$log" && fail "new data dir: $(grep 'soak log' "$log")"
kill -TERM "$sup"
wait_until 5 '! alive "$sup"' || fail "new data dir: supervisor still running 5 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "new data dir: supervisor exited $rc"
echo "21. data dir not there yet: created, plant.log starts with the start line: PASS"

d15="$root/d15"; mkdir -p "$d15"
log="$root/supervisor15.err"
soak="$d15/plant.log"
wport=$((wbase + 15))
$RUNNER "$BIN/supervisor" -t -d "$d15" --sim --web-port $wport 2>"$log" &
sup=$!; sups="$sups $sup"
# status lines of a running hub (0 while plant.log doesn't exist yet)
hub_up() { n=$(grep -c "kind=status name=hub pid=[1-9]" "$soak" 2>/dev/null) || true; echo "${n:-0}"; }
wait_until 10 '[ "$(statuses plantweb)" -ge 2 ] && [ "$(hub_up)" -ge 2 ]' ||
    fail "plantweb run: fewer than 2 status lines for plantweb and the hub"
w1=$(child_pid plantweb); kids="$kids $w1 $(child_pid pumpd) $(child_pid hub)"
grep "kind=status name=plantweb pid=$w1 " "$soak" | tail -n 1 |
    grep -Eq "^${lead}plantweb pid=$w1 running=1 up_s=[0-9]+ restarts=0 rss_kb=[1-9][0-9]* cpu_ms=[0-9]+ hb_age_ms=-?[0-9]+ hb=plantweb pid=$w1 records=[0-9]+ " ||
    fail "plantweb run: its status line isn't in format or lacks its own heartbeat: $(grep 'name=plantweb' "$soak" | tail -n 1)"
webpage() { curl -s -m 10 "http://127.0.0.1:$wport/"; }
row_on() { webpage | grep -q "<td>$1</td><td><span class=\"dot on\"></span>running</td>"; }
wait_until 5 'row_on pumpd && row_on hub && row_on plantweb' || fail "plantweb run: page rows don't show pumpd, hub and plantweb running"
kill -9 "$w1"
wait_until 5 'grep -q "kind=restart name=plantweb pid=[0-9]* restart=1\$" "$soak"' || fail "plantweb run: no kind=restart line after kill -9"
grep -Eq "kind=exit name=plantweb pid=$w1 up_s=[0-9]+ how=signal:9 hung=0 then=restart_in_ms:[0-9]+\$" "$soak" ||
    fail "plantweb run: no kind=exit line for the killed plantweb"
w2=$(child_pid plantweb); kids="$kids $w2"
[ -n "$w2" ] && [ "$w2" != "$w1" ] || fail "plantweb run: no new plantweb pid"
wait_until 5 '[ "$(webpage | grep -c "Pump <b>SIMULATED</b>")" -eq 1 ]' || fail "plantweb run: the restarted plantweb doesn't serve the page"
wait_until 5 'grep -q "kind=status name=plantweb pid=$w2 running=1 .* restarts=1 " "$soak"' || fail "plantweb run: no status line for the new pid with restarts=1"
kill -TERM "$sup"
wait_until 5 '! alive "$sup"' || fail "plantweb run: supervisor still running 5 s after SIGTERM"
rc=0; wait "$sup" || rc=$?
[ "$rc" -eq 0 ] || fail "plantweb run: supervisor exited $rc"
grep -q "\[supervisor\] plantweb (pid $w2) exited 0 (EXIT_OK)" "$log" || fail "plantweb run: plantweb did not exit 0 on SIGTERM"
echo "22. plantweb supervised: page served, rows show pumpd/hub running, in plant.log with its heartbeat; after kill -9: exit + restart lines, new pid $w2 serves the page; SIGTERM: exit 0: PASS"
echo "it_supervisor: PASS"
