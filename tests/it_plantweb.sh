#!/bin/sh
# plantweb, against logs written by tests/mkrecs (fixture values, not measurements). A hub is
# "running" when its LOCK is held, here by flock(1), as store_locked() checks.
#  1. heartbeat: first line once listening, one a second, in the expected format
#  2. no log yet: BLOCKED "No log yet"
#  3. the page matches the log and plantctl status: OK banner, soil, tank, last watering
#  4. records appended while it runs show up (it reads incrementally)
#  5. banners: BLOCKED (engine blocks, hub not running), WATERING, LOCKED OUT with the same
#     reason as plantctl status and "plantctl ack REASON", cleared by an ACK + ACK_SAVED pair
#  6. stale readings: grey cards, no OK banner
#  7. processes from plant.log: running, exited and restarting, restarts, a stale row
#  8. any other path or method: 404
#  9. an idle client doesn't block a second one, and is dropped after CFG_WEB_CLIENT_TIMEOUT_MS
# 10. an oversize request is dropped at once, with no reply
# 11. no fd leak after many requests and drops; it never writes to the data dir
# 12. SIGTERM: exit 0; bad arguments exit 1; a port in use exits 2
set -eu
BIN=${BIN:?BIN not set}
RUNNER=${RUNNER:-}
command -v curl >/dev/null || { echo "FAIL: curl not installed"; exit 1; }
command -v flock >/dev/null || { echo "FAIL: flock(1) not installed (util-linux)"; exit 1; }
root=$(mktemp -d "${TMPDIR:-/tmp}/plant-web-XXXXXX")
pids=""
cleanup() { for p in $pids; do kill -9 "$p" 2>/dev/null || true; done; rm -rf "$root"; }
trap cleanup EXIT
fail() { echo "FAIL: $*"; for f in "$root"/*.err "$root/hb.txt"; do [ -f "$f" ] && { echo "--- $f"; tail -n 15 "$f"; }; done; exit 1; }
wait_until() { n=$(( $1 * 20 )); shift; while ! eval "$1"; do n=$((n - 1)); [ $n -gt 0 ] || return 1; sleep 0.05; done; }
alive() { kill -0 "$1" 2>/dev/null; }
ms() { echo $(( $(date +%s%N) / 1000000 )); }
hb="$root/hb.txt"
lines() { wc -l <"$hb" | tr -d ' '; }
last() { tail -n 1 "$hb" | sed -n "s/.* $1=\([0-9]*\).*/\1/p"; }

# Start plantweb on dir $1, on the first free port from a per-run base.
port=$(( 20000 + $$ % 20000 ))
start_web() {
    tries=0
    while :; do
        : >"$hb"
        $RUNNER "$BIN/plantweb" -d "$1" -p "$port" --heartbeat-fd 3 3>"$hb" 2>"$root/web.err" &
        web=$!; pids="$pids $web"
        if wait_until 20 '[ "$(lines)" -ge 1 ] || ! alive $web'; then
            alive "$web" && return 0
            grep -q 'Address already in use' "$root/web.err" || fail "plantweb exited at start"
        fi
        tries=$((tries + 1)); [ $tries -lt 20 ] || fail "no free port"
        port=$((port + 1))
    done
}
stop_web() { kill -TERM "$web"; wait "$web" || fail "plantweb exit $? on SIGTERM"; }
url="http://127.0.0.1"
page() { curl -s -m 10 "$url:$port/"; }
banner() { page | sed -n 's/.*<section class="banner \([a-z]*\)"><h1>\([A-Z ]*\)<.*/\1 \2/p'; }
# "a hub is running": hold the log's LOCK (flock -o keeps it in flock itself, so killing it frees it)
hub_on() {
    hl="$1/LOCK"
    flock -o "$hl" sleep 300 & lk=$!; pids="$pids $lk"
    wait_until 5 '! flock -n "$hl" true' || fail "could not hold $hl"
}
hub_off() { kill "$lk"; wait "$lk" 2>/dev/null || true; }
recs() { "$BIN/mkrecs" "$@" || fail "mkrecs $*"; }

d="$root/d"; mkdir -p "$d"
start_web "$d"
t0=$(lines); sleep 2.2
[ $(( $(lines) - t0 )) -ge 2 ] || fail "$(( $(lines) - t0 )) heartbeat lines in 2.2 s"
bad=$(grep -Evc "^plantweb pid=$web records=[0-9]+ clients=[0-9]+ accepted=[0-9]+ requests=[0-9]+ pages=[0-9]+ not_found=[0-9]+ dropped=[0-9]+\$" "$hb" || true)
[ "$bad" -eq 0 ] || fail "$bad heartbeat line(s) not in the expected format"
echo "1. heartbeat from the start, $(lines) lines, format ok: PASS"

[ "$(banner)" = "blocked BLOCKED" ] || fail "no log: banner '$(banner)'"
page | grep -q 'No log yet in' || fail "no log: no 'No log yet'"
echo "2. no log yet: BLOCKED, 'No log yet': PASS"

recs "$d" soil=412 level=123 5:20000 6:1 10:0 9:1
hub_on "$d"
[ "$(banner)" = "ok OK" ] || fail "fresh data, blocks 0, hub running: banner '$(banner)'"
p=$(page)
st=$("$BIN/plantctl" -d "$d" status)
soil=$(echo "$st" | sed -n 's/^soil: *\([0-9]*\) raw.*/\1/p')
level=$(echo "$st" | sed -n 's/^level: *\([0-9.]*\) cm.*/\1/p')
[ "$soil" = 412 ] && [ "$level" = 12.3 ] || fail "plantctl status says soil '$soil' level '$level'"
echo "$p" | grep -q "<div class=\"big\">$soil <span" || fail "page soil is not $soil"
echo "$p" | grep -q "<div class=\"big\">$level <span" || fail "page tank is not $level"
echo "$p" | grep -q 'soil dry: waiting before watering' || fail "phase DRY_DWELL not shown"
echo "$p" | grep -q '20.0 s <span class="unit">dose asked for' || fail "last watering dose not shown"
echo "$p" | grep -q '<b>OK</b>: water arrived' || fail "last watering diagnosis not shown"
echo "$p" | grep -q 'Pump <b>SIMULATED</b>' || fail "no 'pump SIMULATED' footer"
echo "$p" | grep -q 'No plant.log: not started by the supervisor' || fail "no plant.log not said"
echo "3. OK banner; soil $soil, tank $level cm as plantctl status; last watering 20.0 s OK: PASS"

hub_off
recs "$d" soil=777
page | grep -q '<div class="big">777 <span' || fail "appended soil=777 not on the page"
echo "4. a record appended while it runs is on the page: PASS"

[ "$(banner)" = "blocked BLOCKED" ] || fail "hub not running: banner '$(banner)'"
page | grep -q 'The hub is not running' || fail "hub not running not said"
recs "$d" 10:0x41
hub_on "$d"
p=$(page)
echo "$p" | grep -q 'SOIL_STALE' && echo "$p" | grep -q 'RATE_LIMIT' || fail "blocks 0x41 not both listed"
[ "$(banner)" = "blocked BLOCKED" ] || fail "blocks 0x41: banner '$(banner)'"
hub_off
recs "$d" 10:0 5:15000 9:3
hub_on "$d"
[ "$(banner)" = "water WATERING" ] || fail "intent open, phase WATERING, hub running: banner '$(banner)'"
hub_off
recs "$d" 6:2 7:1
p=$(page)
why=$("$BIN/plantctl" -d "$d" status | sed -n 's/^lockout: *\([A-Z_]*\).*/\1/p')
[ "$why" = PUMP_NO_FLOW ] || fail "plantctl status lockout '$why'"
[ "$(banner)" = "locked LOCKED OUT" ] || fail "LOCKOUT: banner '$(banner)'"
echo "$p" | grep -q "<b>$why</b> since" || fail "lockout reason $why not shown"
echo "$p" | grep -q "plantctl ack $why" || fail "'plantctl ack $why' not shown"
recs "$d" 8:1 11:1
[ "$(banner)" = "blocked BLOCKED" ] || fail "after ACK + ACK_SAVED (hub not running): banner '$(banner)'"
echo "5. BLOCKED (hub not running; SOIL_STALE + RATE_LIMIT), WATERING, LOCKED OUT $why as plantctl, cleared by ACK + ACK_SAVED: PASS"

recs "$d" -o soil=500 level=150 10:0
hub_on "$d"
p=$(page)
[ "$(echo "$p" | grep -c '<section class="card stale"><h2>\(Soil\|Tank\) <span class="tag">stale</span>')" -eq 2 ] ||
    fail "old soil and tank readings not both grey"
[ "$(banner)" = "blocked BLOCKED" ] && echo "$p" | grep -q 'Sensor readings are older than' ||
    fail "stale readings: banner '$(banner)'"
hub_off
echo "6. readings from an earlier boot: both cards grey, BLOCKED: PASS"

M=$("$BIN/mkrecs" -M)
{
    echo "t=x mono_ms=$((M - 400000)) kind=start pid=1 backend=sim test_timings=0 rev=x dir=$d"
    echo "t=x mono_ms=$((M - 300000)) kind=status name=plantweb pid=7 running=1 up_s=10 restarts=0 rss_kb=1 cpu_ms=0 hb_age_ms=5 hb=plantweb pid=7"
    echo "t=x mono_ms=$((M - 2000)) kind=status name=pumpd pid=8 running=1 up_s=3725 restarts=0 rss_kb=1 cpu_ms=0 hb_age_ms=5 hb=pumpd pid=8 running=0"
    echo "t=x mono_ms=$((M - 2000)) kind=status name=hub pid=9 running=1 up_s=40 restarts=2 rss_kb=1 cpu_ms=0 hb_age_ms=5 hb=hub pid=9"
    echo "t=x mono_ms=$((M - 2000)) kind=status name=sampler pid=10 running=1 up_s=40 restarts=0 rss_kb=1 cpu_ms=0 hb_age_ms=5 hb=sampler pid=10"
    echo "t=x mono_ms=$((M - 1000)) kind=hung name=hub pid=9 silent_ms=5000 hb_age_ms=5000 hb=hub pid=9"
    echo "t=x mono_ms=$((M - 1000)) kind=exit name=hub pid=9 up_s=41 how=signal:9 hung=1 then=restart_in_ms:4000"
    echo "t=x mono_ms=$((M - 900)) kind=exit name=sampler pid=10 up_s=41 how=exited:3 hung=0 then=restart_in_ms:1000"
    echo "t=x mono_ms=$((M - 500)) kind=restart name=sampler pid=11 restart=1"
} >"$d/plant.log"
row() { page | tr '\n' ' ' | sed 's/<tr/\n<tr/g; s/<\/table>/\n/' | grep "<td>$1</td>" | sed 's/<[^>]*>/ /g; s/  */ /g; s/^ //'; }
row pumpd | grep -q '^pumpd running 1 h 2 m 0 ' || fail "pumpd row: '$(row pumpd)'"
row hub | grep -q '^hub exited signal:9, restarting .* 2 ' || fail "hub row: '$(row hub)'"
row sampler | grep -q '^sampler running [0-9]* s 1 ' || fail "sampler row: '$(row sampler)'"
page | grep -q '<tr class="stale"><td>plantweb</td>' || fail "plantweb row (line 300 s old) not grey"
echo "7. processes: pumpd up 1 h 2 m, hub exited signal:9 restarting, sampler restarted once, old row grey: PASS"

for u in /nope /index.html '/?x=1'; do
    c=$(curl -s -o /dev/null -w '%{http_code}' -m 10 "$url:$port$u")
    [ "$c" = 404 ] || fail "GET $u: $c"
done
c=$(curl -s -o /dev/null -w '%{http_code}' -m 10 -X POST "$url:$port/")
[ "$c" = 404 ] || fail "POST /: $c"
echo "8. GET /nope /index.html /?x=1 and POST /: 404: PASS"

"$BIN/webpoke" "$port" idle 8000 >"$root/idle.out" & ip=$!; pids="$pids $ip"
sleep 0.3
t=$(ms); c=$(curl -s -o /dev/null -w '%{http_code}' -m 10 "$url:$port/"); t=$(( $(ms) - t ))
[ "$c" = 200 ] && [ "$t" -lt 1500 ] || fail "second client while one is idle: $c in $t ms"
wait "$ip"
idle_ms=$(sed -n 's/^closed after \([0-9]*\) ms, reply 0 bytes$/\1/p' "$root/idle.out")
[ -n "$idle_ms" ] && [ "$idle_ms" -ge 2500 ] && [ "$idle_ms" -le 5000 ] || fail "idle client: $(cat "$root/idle.out")"
echo "9. a second client got the page in $t ms while one sat idle; the idle one was dropped after $idle_ms ms: PASS"

d0=$(last dropped)
out=$("$BIN/webpoke" "$port" big 4096)
big_ms=$(echo "$out" | sed -n 's/^closed after \([0-9]*\) ms, reply 0 bytes$/\1/p')
[ -n "$big_ms" ] && [ "$big_ms" -lt 1500 ] || fail "oversize request: $out"
wait_until 5 '[ "$(last dropped)" -gt "$d0" ]' || fail "dropped not counted"
echo "10. a 4096-byte request: closed after $big_ms ms with no reply, counted as dropped: PASS"

fp() { find "$1" -exec stat -c '%n %s %Y %a' {} + | sort; find "$1" -type f -exec sha256sum {} + | sort; }
fp "$d" >"$root/before"
fds0=$(ls "/proc/$web/fd" | wc -l)
i=0
while [ $i -lt 30 ]; do
    page >/dev/null; curl -s -o /dev/null -m 10 "$url:$port/x"; "$BIN/webpoke" "$port" big 3000 >/dev/null
    i=$((i + 1))
done
wait_until 5 '[ "$(last clients)" = 0 ]' || fail "clients=$(last clients) after the requests"
fds1=$(ls "/proc/$web/fd" | wc -l)
[ "$fds1" -eq "$fds0" ] || fail "$fds0 fds before 90 requests, $fds1 after"
fp "$d" >"$root/after"
cmp -s "$root/before" "$root/after" || { diff "$root/before" "$root/after"; fail "the data dir changed"; }
echo "11. $fds0 fds before and after 90 requests and drops; data dir unchanged (sizes, mtimes, sha256): PASS"

t=$(ms); stop_web; t=$(( $(ms) - t ))
[ "$t" -lt 3000 ] || fail "SIGTERM took $t ms"
for a in "-p 0" "-p x" "extra" "--heartbeat-fd 2" "--nope"; do
    rc=0; "$BIN/plantweb" -d "$d" $a 2>/dev/null || rc=$?
    [ "$rc" = 1 ] || fail "plantweb $a: exit $rc, want 1"
done
start_web "$d"
rc=0; "$BIN/plantweb" -d "$d" -p "$port" 2>/dev/null || rc=$?
[ "$rc" = 2 ] || fail "second plantweb on port $port: exit $rc, want 2"
stop_web
echo "12. SIGTERM: exit 0 in $t ms; bad arguments exit 1; port in use exits 2: PASS"
echo "it_plantweb: PASS"
