#!/bin/sh
# soak.sh: the 48 h soak on the Pi, one subcommand per step (cs370_plant_feeder/docs/soak.md).
#
#   tools/soak.sh preflight        read-only checks; exit 1 if any FAIL
#   tools/soak.sh install          install and enable the user unit, enable linger (asks for sudo)
#   tools/soak.sh practice         guided practice run with the real unit (asks you to unplug the Uno)
#   tools/soak.sh practice-after-reboot   after the reboot that ends practice: did it come back?
#   tools/soak.sh start            T0: move old data aside, start the unit, print the schedule
#   tools/soak.sh check            read-only check-in (every 12 h)
#   tools/soak.sh fault-unplug     the planned fault at T0+20h: unplug the Uno ...
#   tools/soak.sh fault-replug     ... and plug it back in 10 min later
#   tools/soak.sh note "text"      timestamped note in ~/soak-notes.txt
#   tools/soak.sh end [--force]    after 48 h: save the page, stop the unit, tools/soak_collect.sh
#
# NOT RUN ON THE PI YET: written and checked in a Linux container only (soak.md says what was
# tested where). The pump stays SIMULATED (--sim) for the whole soak.
#
# It never deletes anything: earlier data is moved aside, never removed.
set -eu

repo=$(cd "$(dirname "$0")/.." && pwd)
want_repo="$HOME/CS370-plant-watering" # the unit's ExecStart hard-codes this path
me=$(id -un)
bin="$repo/build/bin"
data="$HOME/plant-data" # CFG_DATA_DIR_DEFAULT; the unit passes -d %h/plant-data
log="$data/plant.log"   # the supervisor's soak log (CFG_STATUS_LOG_FILE)
unit=plant-supervisor
unit_src="$repo/tools/plant-supervisor.service"
unit_dir="$HOME/.config/systemd/user"
unit_dst="$unit_dir/$unit.service"
port=8370 # CFG_WEB_PORT
t0file="$HOME/soak-T0.txt"   # written by start
notes="$HOME/soak-notes.txt" # appended to by start, check, fault-*, note, end
dev=$(sed -n 's/^#define CFG_SERIAL_DEV *"\([^"]*\)".*/\1/p' "$repo/src/common/config.h")

die() { echo "soak.sh: $*" >&2; exit 1; }
usage() {
    cat >&2 <<EOF
usage: $0 COMMAND
  preflight              read-only checks before a run; exit 1 if any FAIL
  install                install and enable the user unit, enable linger (asks for sudo)
  practice               guided practice run with the real unit on ~/plant-data
  practice-after-reboot  after practice's reboot: check the unit came back, then stop it
  start                  T0: move old data aside, start the unit, check it, print the schedule
  check                  read-only check-in; appends a summary line to ~/soak-notes.txt
  fault-unplug           the planned fault: unplug the Uno (at T0+20h), record and show it
  fault-replug           ... plug it back in 10 min later, wait for the recovery, show it
  note "text"            append a timestamped note to ~/soak-notes.txt
  end [--force]          after 48 h (--force: earlier): save the page, stop, collect
EOF
    exit 1
}

nfail=0
nwarn=0
npass=0
ok() { echo "ok    $*"; }
pass() { echo "PASS  $*"; npass=$((npass + 1)); }
warn() { echo "warn  $*"; nwarn=$((nwarn + 1)); }
fail() { echo "FAIL  $*"; nfail=$((nfail + 1)); }
indent() { sed 's/^/        /'; }

# Lines in the soak log so far (0 if there is none), and the lines after the first $1.
nlines() { if [ -f "$log" ]; then wc -l <"$log" | tr -d ' '; else echo 0; fi; }
since() { if [ -f "$log" ]; then tail -n +"$(($1 + 1))" "$log"; fi; }

stamp() { date '+%Y-%m-%d %H:%M:%S'; }
# The unit's journal from time $1 ("YYYY-MM-DD HH:MM:SS") on, message text only. Empty if the
# journal isn't kept per user (soak.md §4 has the sudo alternative).
jsince() { journalctl --user -u "$unit" --since "$1" --no-pager -o cat 2>/dev/null || true; }

# plantctl status's "blocks:" line, e.g. "blocks:     0x03 SOIL_STALE LEVEL_STALE (seq ...)".
blocks_line() { "$bin/plantctl" -d "$data" status 2>/dev/null | grep '^blocks:' || true; }
has_stale() { case $(blocks_line) in *SOIL_STALE* | *LEVEL_STALE*) return 0 ;; *) return 1 ;; esac; }

# wait_until SECS CMD...: run CMD now and then once a second until it succeeds (0) or SECS
# seconds have passed (1).
wait_until() {
    w_left=$1
    shift
    while ! "$@"; do
        [ "$w_left" -gt 0 ] || return 1
        w_left=$((w_left - 1))
        sleep 1
    done
}

# ask TEXT: print it and wait for Enter.
ask() {
    printf '\n>>> %s\n    Press Enter when done. ' "$*"
    read -r _ || die "no input (run it from a terminal)"
}

# check_stop TIME: after `systemctl --user stop` at TIME, did the supervisor stop cleanly?
# ("[supervisor] stopped; exit 0" and no child left for SIGKILL.) One PASS/FAIL/warn line.
check_stop() {
    j=$(jsince "$1")
    if [ "$(systemctl --user is-active "$unit" 2>/dev/null || true)" = active ]; then
        fail "$2: $unit is still active after the stop"
    elif [ -z "$j" ]; then
        warn "$2: nothing in journalctl --user -u $unit; check by hand: sudo journalctl _SYSTEMD_USER_UNIT=$unit.service --since '$1' | tail -n 8"
    elif printf '%s\n' "$j" | grep -q 'still running: SIGKILL'; then
        fail "$2: a child had to be SIGKILLed:"
        printf '%s\n' "$j" | tail -n 8 | indent
    elif printf '%s\n' "$j" | grep -q '\[supervisor\] stopped; exit 0'; then
        pass "$2: clean stop ([supervisor] stopped; exit 0, no SIGKILL)"
    else
        fail "$2: no '[supervisor] stopped; exit 0' in the journal since $1:"
        printf '%s\n' "$j" | tail -n 8 | indent
    fi
}

# ---------------------------------------------------------------------------------------------
# preflight: read-only. One line per check; returns 1 if any FAIL.
preflight() {
    nfail=0
    nwarn=0

    if [ "$repo" = "$want_repo" ]; then
        ok "repo is at $want_repo"
    else
        fail "repo is at $repo, not $want_repo (the unit's ExecStart expects $want_repo; the path is case-sensitive)"
    fi

    br=$(git -C "$repo" rev-parse --abbrev-ref HEAD 2>/dev/null || echo '?')
    if [ "$br" = main ]; then ok "on branch main"; else fail "on branch $br, not main"; fi

    st=$(git -C "$repo" status --porcelain 2>&1 || true)
    if [ -z "$st" ]; then
        ok "git status is clean"
    else
        fail "git status is not clean (rev= in the soak log can't show local changes):"
        printf '%s\n' "$st" | sed 's/^/        /'
    fi

    head_full=$(git -C "$repo" rev-parse HEAD 2>/dev/null || echo '?')
    if timeout 20 git -C "$repo" fetch -q origin main >/dev/null 2>&1; then
        fetched=1
    else
        fetched=0
        warn "git fetch origin main failed or took over 20 s (offline?): comparing with the last fetched origin/main"
    fi
    om=$(git -C "$repo" rev-parse origin/main 2>/dev/null || echo '?')
    if [ "$head_full" = "$om" ]; then
        ok "HEAD is origin/main ($(git -C "$repo" rev-parse --short HEAD))"
    elif [ "$fetched" = 1 ]; then
        fail "HEAD $head_full is not origin/main $om: git pull --ff-only, then make"
    else
        fail "HEAD $head_full is not the last fetched origin/main $om"
    fi

    short=$(git -C "$repo" rev-parse --short HEAD 2>/dev/null || echo '?')
    gitrev_file="$repo/build/obj/gitrev"
    built=$(cat "$gitrev_file" 2>/dev/null || echo none)
    if [ "$built" = "$short" ]; then
        ok "build is from HEAD ($gitrev_file = $short)"
    else
        fail "build is from $built, HEAD is $short: run make"
    fi
    missing=
    for b in hub sampler plantctl pumpd supervisor plantweb; do
        [ -x "$bin/$b" ] || missing="$missing $b"
    done
    if [ -z "$missing" ]; then
        ok "all six binaries in build/bin"
    else
        fail "missing in build/bin:$missing: run make"
    fi
    # gitrev is rewritten when HEAD changes and the supervisor is rebuilt right after it, so a
    # supervisor older than gitrev means make stopped half way.
    if [ -x "$bin/supervisor" ] && [ -f "$gitrev_file" ] && [ -n "$(find "$gitrev_file" -newer "$bin/supervisor")" ]; then
        fail "build/bin/supervisor is older than $gitrev_file (make did not finish): run make"
    fi

    if id -nG | tr ' ' '\n' | grep -qx dialout; then
        ok "$me is in dialout"
    else
        fail "$me is not in dialout: sudo usermod -aG dialout $me, then reboot (soak.md §3)"
    fi

    if [ -z "$dev" ]; then
        fail "could not read CFG_SERIAL_DEV from src/common/config.h"
    elif [ ! -e "$dev" ]; then
        fail "$dev does not exist (Uno unplugged, or another id: ls -l /dev/serial/by-id/)"
    elif [ -r "$dev" ] && [ -w "$dev" ]; then
        ok "$dev exists, readable and writable"
    else
        fail "$dev exists but is not readable and writable by $me (dialout? soak.md §3)"
    fi

    running=
    for p in supervisor hub sampler pumpd plantweb; do
        pids=$(pgrep -x "$p" 2>/dev/null | tr '\n' ' ' | sed 's/ $//' || true)
        [ -z "$pids" ] || running="$running $p($pids)"
    done
    if [ -z "$running" ]; then
        ok "no supervisor, hub, sampler, pumpd or plantweb running"
    else
        fail "already running:$running"
    fi
    if systemctl --user is-active --quiet "$unit" 2>/dev/null; then
        fail "$unit is active: systemctl --user stop $unit"
    else
        ok "$unit is not active"
    fi

    if ! command -v ss >/dev/null 2>&1; then
        warn "ss not found: port $port not checked"
    elif ss -ltn 2>/dev/null | awk -v p=":$port" 'NR > 1 && substr($4, length($4) - length(p) + 1) == p { f = 1 } END { exit !f }'; then
        fail "something listens on port $port: ss -ltnp | grep $port"
    else
        ok "port $port is free"
    fi

    if [ ! -f "$unit_dst" ]; then
        fail "unit not installed at $unit_dst: tools/soak.sh install"
    elif cmp -s "$unit_src" "$unit_dst"; then
        ok "unit installed, identical to tools/plant-supervisor.service"
    else
        fail "$unit_dst differs from tools/plant-supervisor.service: tools/soak.sh install"
    fi

    linger=$(loginctl show-user "$me" -p Linger 2>/dev/null || true)
    if [ "$linger" = Linger=yes ]; then
        ok "linger enabled"
    else
        fail "linger not enabled (${linger:-no answer from loginctl}): tools/soak.sh install"
    fi

    if systemctl --user is-enabled --quiet "$unit" 2>/dev/null; then
        ok "$unit is enabled (starts at boot)"
    else
        warn "$unit is not enabled: it won't come back after a reboot (tools/soak.sh install)"
    fi

    avail_kb=$(df -Pk "$HOME" | awk 'NR == 2 { print $4 }')
    if [ "${avail_kb:-0}" -ge 1048576 ]; then
        ok "$((avail_kb / 1024)) MB free in $HOME"
    else
        fail "only $((${avail_kb:-0} / 1024)) MB free in $HOME (need 1 GB)"
    fi

    ntp=$(timedatectl show -p NTPSynchronized --value 2>/dev/null || true)
    if [ "$ntp" = yes ]; then
        ok "clock synchronized (NTP)"
    else
        warn "clock not synchronized (NTPSynchronized=${ntp:-?}): t= in the soak log may be off; mono_ms is still right"
    fi

    # 15 s of real frames. Only when nothing else holds the port (two readers would split the
    # frames between them).
    if [ -n "$running" ] || systemctl --user is-active --quiet "$unit" 2>/dev/null; then
        fail "sampler read skipped: something is already running (see above)"
    elif [ ! -x "$bin/sampler" ] || [ -z "$dev" ] || [ ! -r "$dev" ]; then
        fail "sampler read skipped: no build/bin/sampler or no readable $dev"
    else
        echo "      reading the Uno for 15 s (build/bin/sampler -p) ..."
        out=$(timeout 15 "$bin/sampler" -p 2>&1 || true)
        frames=$(printf '%s\n' "$out" | grep -cE '^soil_raw=[0-9]+ level=' || true)
        if [ "${frames:-0}" -ge 8 ]; then
            ok "sampler -p: $frames frames in 15 s; last: $(printf '%s\n' "$out" | grep -E '^soil_raw=' | tail -n 1)"
        else
            fail "sampler -p: ${frames:-0} frames in 15 s (need 8). It printed:"
            printf '%s\n' "$out" | tail -n 10 | sed 's/^/        /'
        fi
    fi

    echo "preflight: $nfail FAIL, $nwarn warn"
    [ "$nfail" -eq 0 ]
}

# ---------------------------------------------------------------------------------------------
# install: copy the unit, daemon-reload, enable it, enable linger. Safe to run again.
install_unit() {
    [ "$repo" = "$want_repo" ] || die "the repo must be at $want_repo (it is at $repo): the unit's ExecStart expects that path"
    mkdir -p "$unit_dir"
    if [ -f "$unit_dst" ] && cmp -s "$unit_src" "$unit_dst"; then
        echo "unit already installed at $unit_dst (identical)"
    else
        if [ -f "$unit_dst" ]; then
            keep="$unit_dst.before-$(date +%Y%m%d-%H%M%S)"
            mv "$unit_dst" "$keep"
            echo "the installed unit was different: moved it to $keep"
        fi
        cp "$unit_src" "$unit_dst"
        echo "installed $unit_dst"
    fi
    systemctl --user daemon-reload
    systemctl --user enable "$unit"
    echo "enabled $unit (starts with your user manager; with linger, at boot)"
    if [ "$(loginctl show-user "$me" -p Linger 2>/dev/null || true)" = Linger=yes ]; then
        echo "linger already enabled for $me"
    else
        echo "Enabling linger so the unit starts at boot without a login."
        echo "This runs: sudo loginctl enable-linger $me  (sudo will ask for your password)"
        sudo loginctl enable-linger "$me"
        if [ "$(loginctl show-user "$me" -p Linger 2>/dev/null || true)" = Linger=yes ]; then
            echo "linger enabled"
        else
            die "linger still not enabled: check loginctl show-user $me -p Linger"
        fi
    fi
    echo "install: done. Next: tools/soak.sh preflight"
}

# ---------------------------------------------------------------------------------------------
# practice: the real unit on ~/plant-data, checked step by step (soak.md §5). Only the soak log
# lines written after its own start are checked, so an older ~/plant-data doesn't matter (start
# moves it aside later). Never deletes anything.

sampler_killed_and_back() { # $1 log mark, $2 the killed pid
    since "$1" | grep -q " kind=exit name=sampler pid=$2 .* how=signal:9 " &&
        since "$1" | grep -q ' kind=restart name=sampler pid=[1-9]'
}
sampler_exited_3() { since "$1" | grep -q ' kind=exit name=sampler .* how=exited:3 '; }
back_after_replug() { # $1 log mark: a sampler restart since, it is running, no stale block
    since "$1" | grep -q ' kind=restart name=sampler pid=[1-9]' &&
        pgrep -x -U "$(id -u)" sampler >/dev/null && [ -n "$(blocks_line)" ] && ! has_stale
}
status_round() { # $1 log mark: a running=1 status line for all five since
    for n in pumpd hub sampler plantweb supervisor; do
        since "$1" | grep -q " kind=status name=$n pid=[0-9]* running=1 " || return 1
    done
}
page_code() { curl -s -m 5 -o /dev/null -w '%{http_code}' "http://localhost:$port/" 2>/dev/null || true; }

# The checks right after a start at log mark $1 (practice and start): start line, start order,
# first status round, nothing killed or restarted, the page.
check_started() {
    short=$(git -C "$repo" rev-parse --short HEAD)
    sl=$(since "$1" | grep ' kind=start ' || true)
    case $sl in
    "") fail "start line: no kind=start line in $log" ;;
    *" kind=start pid="*" backend=sim test_timings=0 rev=$short dir="*)
        if [ "$(printf '%s\n' "$sl" | wc -l)" -eq 1 ]; then
            pass "start line: backend=sim test_timings=0 rev=$short"
        else
            fail "more than one start line (the supervisor itself restarted):"
            printf '%s\n' "$sl" | indent
        fi
        ;;
    *) fail "start line: expected backend=sim test_timings=0 rev=$short, got: $sl" ;;
    esac

    order=$(jsince "$2" | sed -n 's/.*\[supervisor\] started \([a-z]*\) pid .*/\1/p' | tr '\n' ' ')
    case $order in
    "pumpd hub sampler plantweb ") pass "start order: pumpd hub sampler plantweb" ;;
    "") warn "start order: nothing in journalctl --user -u $unit; check by hand: sudo journalctl _SYSTEMD_USER_UNIT=$unit.service --since '$2' | grep started" ;;
    *) fail "start order: ${order}(expected pumpd hub sampler plantweb, each once)" ;;
    esac

    if status_round "$1"; then
        pass "status round: pumpd, hub, sampler, plantweb and supervisor running=1"
    else
        fail "status round: not every process has a running=1 status line yet:"
        since "$1" | grep ' kind=status ' | tail -n 5 | indent
    fi

    bad=$(since "$1" | grep -E ' kind=(hung|exit|restart) ' || true)
    if [ -z "$bad" ]; then
        pass "nothing hung, exited or restarted"
    else
        fail "hung/exit/restart lines:"
        printf '%s\n' "$bad" | indent
    fi

    code=$(page_code)
    if [ "$code" = 200 ]; then pass "status page: localhost:$port/ answers 200"; else fail "status page: localhost:$port/ answered '${code:-nothing}' (soak.md §8)"; fi
}

practice() {
    echo "== preflight"
    preflight || die "preflight has FAIL lines: fix them first"
    systemctl --user is-enabled --quiet "$unit" 2>/dev/null ||
        die "$unit is not enabled (the reboot test needs it): tools/soak.sh install"
    nfail=0
    nwarn=0
    npass=0

    echo
    echo "== practice run: the real unit on $data, pump SIMULATED. About 5 min, plus unplugging"
    echo "   and replugging the Uno when asked."
    mark=$(nlines)
    [ "$mark" -eq 0 ] || echo "   $log already has $mark lines: only the lines after them are checked."
    t0=$(stamp)
    echo "$t0 systemctl --user start $unit"
    systemctl --user start "$unit"
    echo "waiting 75 s for the first status round ..."
    sleep 75
    check_started "$mark" "$t0"
    echo "---- plantctl status"
    "$bin/plantctl" -d "$data" status || true
    echo "----"

    # Kill the sampler: the supervisor logs the exit and restarts it after 1 s.
    spid=$(pgrep -x -U "$(id -u)" sampler | head -n 1 || true)
    if [ -z "$spid" ]; then
        fail "kill -9 sampler: no sampler running"
    else
        m=$(nlines)
        echo "$(stamp) kill -9 sampler (pid $spid)"
        kill -9 "$spid"
        if wait_until 5 sampler_killed_and_back "$m" "$spid"; then
            pass "kill -9 sampler: exit (signal:9) and restart logged within 5 s"
        else
            fail "kill -9 sampler: no exit+restart lines within 5 s"
        fi
        since "$m" | grep 'name=sampler' | indent
    fi

    # The planned soak fault, practised: unplug the Uno for 20 s.
    ask "UNPLUG the Uno's USB cable from the Pi now."
    m=$(nlines)
    echo "$(stamp) unplugged; waiting 20 s ..."
    sleep 20
    if sampler_exited_3 "$m"; then
        pass "unplug: sampler exited 3 (EXIT_DEVICE)"
    else
        fail "unplug: no 'kind=exit name=sampler ... how=exited:3' line within 20 s"
    fi
    since "$m" | grep -E 'kind=(exit|restart) name=sampler' | tail -n 4 | indent
    bl=$(blocks_line)
    case $bl in
    *SOIL_STALE*LEVEL_STALE*) pass "unplug: the hub blocks SOIL_STALE and LEVEL_STALE" ;;
    *) fail "unplug: expected SOIL_STALE and LEVEL_STALE in plantctl status" ;;
    esac
    echo "$bl" | indent

    ask "PLUG the Uno back in."
    m=$(nlines)
    t=$(date +%s)
    echo "$(stamp) replugged; waiting up to 75 s for a sampler restart and the stale blocks to clear ..."
    if wait_until 75 back_after_replug "$m"; then
        pass "replug: sampler restarted and the stale blocks cleared after $(($(date +%s) - t)) s"
    else
        fail "replug: sampler not back or stale blocks not cleared within 75 s"
    fi
    since "$m" | grep -E 'kind=(exit|restart) name=sampler' | tail -n 4 | indent
    blocks_line | indent

    t=$(stamp)
    echo "$t systemctl --user stop $unit"
    systemctl --user stop "$unit"
    sleep 2
    check_stop "$t" "stop"

    echo
    echo "practice: $npass PASS, $nfail FAIL, $nwarn warn"
    echo "Next: the boot test. The unit is enabled, so it should start by itself:"
    echo "    sudo reboot"
    echo "    # then, over ssh, without starting anything:"
    echo "    cd ~/CS370-plant-watering && tools/soak.sh practice-after-reboot"
    [ "$nfail" -eq 0 ]
}

practice_after_reboot() {
    nfail=0
    nwarn=0
    npass=0
    [ -f "$log" ] || die "no $log: run tools/soak.sh practice first"
    if systemctl --user is-active --quiet "$unit" 2>/dev/null; then
        pass "$unit is active after the reboot"
    else
        fail "$unit is not active: systemctl --user status $unit --no-pager (soak.md §8, 'It didn't come back after a reboot')"
        echo "practice-after-reboot: $npass PASS, $nfail FAIL, $nwarn warn"
        return 1
    fi
    starts=$(grep -c ' kind=start ' "$log" || true)
    last=$(grep ' kind=start ' "$log" | tail -n 1 || true)
    lpid=$(printf '%s\n' "$last" | sed -n 's/.* kind=start pid=\([0-9]*\) .*/\1/p')
    mpid=$(systemctl --user show -p MainPID --value "$unit" 2>/dev/null || true)
    echo "      system booted: $(uptime -s 2>/dev/null || echo '?')"
    echo "      last start line: $last"
    if [ "${starts:-0}" -ge 2 ] && [ -n "$lpid" ] && [ "$lpid" = "$mpid" ]; then
        pass "a second kind=start line ($starts in all), written by the running supervisor (pid $mpid)"
    else
        fail "expected at least 2 kind=start lines, the last from the running supervisor (pid ${mpid:-?}); found $starts, last pid ${lpid:-?}"
    fi
    m=$(grep -n ' kind=start ' "$log" | tail -n 1 | cut -d: -f1)
    m=$((${m:-1} - 1))
    if wait_until 75 status_round "$m"; then
        pass "status round since that start: all five running=1"
    else
        fail "no full status round within 75 s of that start"
    fi
    t=$(stamp)
    echo "$t systemctl --user stop $unit"
    systemctl --user stop "$unit"
    sleep 2
    check_stop "$t" "stop"
    echo
    echo "practice-after-reboot: $npass PASS, $nfail FAIL, $nwarn warn"
    echo "The unit stays ENABLED: a reboot before the soak starts it again on $data."
    echo "That's fine: tools/soak.sh start moves whatever is in $data aside first."
    [ "$nfail" -eq 0 ]
}

# ---------------------------------------------------------------------------------------------
# The soak itself (soak.md §6): start, check, fault-unplug, fault-replug, note, end. Everything
# they record goes to ~/soak-T0.txt and ~/soak-notes.txt, which soak_collect.sh copies.

t0_epoch() { sed -n 's/^t0_epoch=\([0-9][0-9]*\)$/\1/p' "$t0file" 2>/dev/null | head -n 1; }
hm() { printf '%dh%02dm' $(($1 / 3600)) $(($1 % 3600 / 60)); }  # seconds -> 12h05m
at() { date -d "@$1" '+%a %b %d %H:%M'; }                         # epoch -> clock time (GNU date)
since_t0() {
    t=$(t0_epoch)
    if [ -n "$t" ]; then hm $(($(date +%s) - t)); else echo '?'; fi
}
addnote() { echo "$(stamp) $*" >>"$notes"; }
count() { if [ -f "$log" ]; then grep -c " kind=$1 " "$log" || true; else echo 0; fi; }

schedule() {
    t=$1
    echo "== schedule (T0 = $(at "$t"))"
    printf '  %-17s %s\n' \
        "$(at $((t + 12 * 3600)))" "T0+12h  check-in:      tools/soak.sh check" \
        "$(at $((t + 20 * 3600)))" "T0+20h  fault:         tools/soak.sh fault-unplug" \
        "$(at $((t + 20 * 3600 + 600)))" "T0+20h10 fault ends:    tools/soak.sh fault-replug" \
        "$(at $((t + 24 * 3600)))" "T0+24h  check-in:      tools/soak.sh check" \
        "$(at $((t + 36 * 3600)))" "T0+36h  check-in:      tools/soak.sh check" \
        "$(at $((t + 48 * 3600)))" "T0+48h  end:           tools/soak.sh end"
    echo "  Anything else you notice: tools/soak.sh note \"text\"."
    echo "  No make, make test, git pull or preflight until the end (soak.md)."
}

start_soak() {
    if systemctl --user is-active --quiet "$unit" 2>/dev/null; then
        echo "soak.sh: $unit is already active. It stays enabled after practice, so a reboot" >&2
        echo "starts it on $data. Stop it first:" >&2
        echo "    systemctl --user stop $unit" >&2
        echo "then run tools/soak.sh start again: it moves the data that run wrote in $data aside" >&2
        echo "(to ~/plant-data-before-soak-<timestamp>) with everything else there." >&2
        exit 1
    fi
    echo "== preflight"
    preflight || die "preflight has FAIL lines: fix them first (nothing was moved or started)"
    nfail=0
    nwarn=0
    npass=0

    ts=$(date +%Y%m%d-%H%M%S)
    if [ -e "$data" ] && [ -n "$(ls -A "$data" 2>/dev/null)" ]; then
        aside="$HOME/plant-data-before-soak-$ts"
        [ ! -e "$aside" ] || die "$aside exists already; try again in a second"
        mv "$data" "$aside"
        echo "moved $data to $aside"
    fi
    for f in "$t0file" "$notes"; do
        if [ -e "$f" ]; then
            mv "$f" "${f%.txt}-before-soak-$ts.txt"
            echo "moved $f to ${f%.txt}-before-soak-$ts.txt"
        fi
    done

    t0=$(date +%s)
    {
        echo "t0_epoch=$t0"
        echo "T0: $(date -d "@$t0")"
        echo
        echo '$ git log -1'
        git -C "$repo" log -1
        echo
        echo '$ git status --short   (empty = no local changes)'
        git -C "$repo" status --short
        echo
        echo '$ df -h ~'
        df -h "$HOME"
        echo
        echo '$ uname -a'
        uname -a
    } >"$t0file"
    echo "wrote $t0file"
    tstart=$(stamp)
    echo "$tstart systemctl --user start $unit"
    systemctl --user start "$unit"
    addnote "start: T0, $unit started (rev $(git -C "$repo" rev-parse --short HEAD))"
    echo "waiting 75 s for the first status round ..."
    sleep 75
    check_started 0 "$tstart"
    { echo; schedule "$t0"; } | tee -a "$t0file"
    echo
    if [ "$nfail" -eq 0 ]; then
        addnote "start: checks passed ($npass PASS, $nwarn warn)"
        echo "start: $npass PASS, $nwarn warn. The soak is running: T0 = $(at "$t0")."
    else
        addnote "start: $nfail FAIL after the start ($npass PASS, $nwarn warn)"
        echo "start: $nfail FAIL. The unit is still running: see soak.md §8 before deciding to stop it."
    fi
    [ "$nfail" -eq 0 ]
}

check_soak() {
    [ -f "$t0file" ] || echo "warn  no $t0file: was the soak started with tools/soak.sh start?"
    act=$(systemctl --user is-active "$unit" 2>/dev/null || true)
    echo "unit:      ${act:-?}"
    echo "since T0:  $(since_t0)"
    echo "---- last 5 lines of $log"
    tail -n 5 "$log" 2>/dev/null || echo "(no $log)"
    h=$(count hung)
    e=$(count exit)
    r=$(count restart)
    s=$(count start)
    echo "---- kind=hung $h, exit $e, restart $r (start lines: $s)"
    code=$(page_code)
    echo "page:      localhost:$port/ -> ${code:-nothing}"
    echo "---- plantctl status"
    ps=$("$bin/plantctl" -d "$data" status 2>&1 || true)
    printf '%s\n' "$ps"
    bl=$(printf '%s\n' "$ps" | sed -n 's/^blocks: *//p' | sed 's/ (seq .*//')
    lo=$(printf '%s\n' "$ps" | sed -n 's/^lockout: *//p')
    line="check: since_T0=$(since_t0) unit=${act:-?} hung=$h exit=$e restart=$r start=$s page=${code:-none} blocks=[$bl] lockout=[$lo]"
    addnote "$line"
    echo "----"
    echo "appended to $notes: $line"
    [ "$act" = active ]
}

fault_unplug() {
    [ -f "$t0file" ] || echo "warn  no $t0file: was the soak started with tools/soak.sh start?"
    echo "since T0: $(since_t0) (the plan: about 20h00m)"
    ask "UNPLUG the Uno's USB cable from the Pi now."
    m=$(nlines)
    t=$(date +%s)
    addnote "FAULT unplug: Uno USB unplugged; since_T0=$(since_t0) epoch=$t mark=$m"
    echo "$(stamp) recorded in $notes; waiting 20 s ..."
    sleep 20
    since "$m" | grep -E 'kind=(exit|restart) name=sampler' | indent
    bl=$(blocks_line)
    echo "$bl" | indent
    case $bl in
    *SOIL_STALE*LEVEL_STALE*) stale=1 ;;
    *) stale=0 ;;
    esac
    if sampler_exited_3 "$m" && [ "$stale" = 1 ]; then
        msg="as expected: sampler exited 3, hub blocks SOIL_STALE and LEVEL_STALE"
    else
        msg="NOT as expected (sampler exit 3 seen: $(sampler_exited_3 "$m" && echo yes || echo no); both stale blocks: $([ "$stale" = 1 ] && echo yes || echo no))"
    fi
    addnote "FAULT unplug after 20 s: $msg"
    echo "$msg"
    echo "Plug it back in 10 minutes after the unplug, at $(date -d "@$((t + 600))" +%H:%M), with: tools/soak.sh fault-replug"
}

fault_replug() {
    um=$(sed -n 's/.* FAULT unplug: .* mark=\([0-9][0-9]*\)$/\1/p' "$notes" 2>/dev/null | tail -n 1)
    ue=$(sed -n 's/.* FAULT unplug: .* epoch=\([0-9][0-9]*\) .*/\1/p' "$notes" 2>/dev/null | tail -n 1)
    if [ -n "$ue" ]; then
        echo "unplugged $(hm $(($(date +%s) - ue))) ago (the plan: 10 min)"
    else
        echo "warn  no 'FAULT unplug' line in $notes (was tools/soak.sh fault-unplug run?)"
    fi
    ask "PLUG the Uno back in."
    m=$(nlines)
    t=$(date +%s)
    out=${ue:+$(hm $((t - ue)))}
    addnote "FAULT replug: Uno plugged back in; out for ${out:-?} epoch=$t mark=$m"
    echo "$(stamp) recorded in $notes; waiting up to 75 s for a sampler restart and the stale blocks to clear ..."
    rc=0
    if wait_until 75 back_after_replug "$m"; then
        msg="recovered: sampler restarted and the stale blocks cleared $(($(date +%s) - t)) s after the replug"
    else
        msg="NOT recovered within 75 s of the replug (sampler restart and stale blocks cleared: see the lines above it)"
        rc=1
    fi
    echo "---- sampler exit/restart lines since the unplug"
    since "${um:-$m}" | grep -E 'kind=(exit|restart) name=sampler' | indent
    blocks_line | indent
    addnote "FAULT replug: $msg"
    echo "$msg"
    return "$rc"
}

note() {
    if [ $# -eq 0 ] || [ -z "$*" ]; then usage; fi
    addnote "note: $*"
    echo "appended to $notes"
}

end_soak() {
    force=0
    case ${1:-} in
    --force) force=1 ;;
    "") ;;
    *) usage ;;
    esac
    t0=$(t0_epoch)
    [ -n "$t0" ] || die "no t0_epoch= in $t0file: was the soak started with tools/soak.sh start?"
    el=$(($(date +%s) - t0))
    if [ "$el" -lt $((48 * 3600)) ]; then
        [ "$force" = 1 ] || die "only $(hm "$el") since T0; the soak is 48h00m (ends $(at $((t0 + 48 * 3600)))). --force ends it early, and then it is not a 48 h soak: say so."
        echo "--force: ending after $(hm "$el"), before 48 h"
    fi
    nfail=0
    nwarn=0
    npass=0
    addnote "end: since_T0=$(hm "$el")$([ "$force" = 1 ] && [ "$el" -lt $((48 * 3600)) ] && echo ' (--force: before 48 h)')"

    page="$HOME/plant-page.html"
    if [ -e "$page" ]; then
        mv "$page" "$page.before-$(date +%Y%m%d-%H%M%S)"
        echo "moved the earlier $page aside"
    fi
    html=$(curl -s -m 5 "http://localhost:$port/" 2>/dev/null || true)
    if [ -n "$html" ]; then
        printf '%s\n' "$html" >"$page"
        pass "saved the status page to $page"
    else
        fail "could not save the status page (curl localhost:$port/ got nothing); soak_collect.sh will say so"
    fi

    [ "$(systemctl --user is-active "$unit" 2>/dev/null || true)" = active ] ||
        warn "$unit was not active before the stop"
    t=$(stamp)
    echo "$t systemctl --user stop $unit"
    systemctl --user stop "$unit"
    sleep 2
    check_stop "$t" "stop"
    addnote "end: unit stopped ($npass PASS, $nfail FAIL, $nwarn warn before collecting)"

    echo "== tools/soak_collect.sh"
    "$repo/tools/soak_collect.sh" || fail "tools/soak_collect.sh failed (see above)"
    echo
    echo "end: $npass PASS, $nfail FAIL, $nwarn warn"
    echo "The unit is still enabled. If the Pi shouldn't run it at the next boot:"
    echo "    systemctl --user disable $unit"
    [ "$nfail" -eq 0 ]
}

[ $# -ge 1 ] || usage
cmd=$1
shift
case $cmd in
preflight) [ $# -eq 0 ] || usage; preflight ;;
install) [ $# -eq 0 ] || usage; install_unit ;;
practice) [ $# -eq 0 ] || usage; practice ;;
practice-after-reboot) [ $# -eq 0 ] || usage; practice_after_reboot ;;
start) [ $# -eq 0 ] || usage; start_soak ;;
check) [ $# -eq 0 ] || usage; check_soak ;;
fault-unplug) [ $# -eq 0 ] || usage; fault_unplug ;;
fault-replug) [ $# -eq 0 ] || usage; fault_replug ;;
note) note "$@" ;;
end) [ $# -le 1 ] || usage; end_soak "$@" ;;
*) usage ;;
esac
