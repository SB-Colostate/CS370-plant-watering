#!/bin/sh
# soak.sh: the 48 h soak on the Pi, one subcommand per step (cs370_plant_feeder/docs/soak.md).
#
#   tools/soak.sh preflight        read-only checks; exit 1 if any FAIL
#   tools/soak.sh install          install and enable the user unit, enable linger (asks for sudo)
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
unit=plant-supervisor
unit_src="$repo/tools/plant-supervisor.service"
unit_dir="$HOME/.config/systemd/user"
unit_dst="$unit_dir/$unit.service"
port=8370 # CFG_WEB_PORT
dev=$(sed -n 's/^#define CFG_SERIAL_DEV *"\([^"]*\)".*/\1/p' "$repo/src/common/config.h")

die() { echo "soak.sh: $*" >&2; exit 1; }
usage() {
    cat >&2 <<EOF
usage: $0 COMMAND
  preflight              read-only checks before a run; exit 1 if any FAIL
  install                install and enable the user unit, enable linger (asks for sudo)
EOF
    exit 1
}

nfail=0
nwarn=0
ok() { echo "ok    $*"; }
warn() { echo "warn  $*"; nwarn=$((nwarn + 1)); }
fail() { echo "FAIL  $*"; nfail=$((nfail + 1)); }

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

[ $# -ge 1 ] || usage
cmd=$1
shift
case $cmd in
preflight) [ $# -eq 0 ] || usage; preflight ;;
install) [ $# -eq 0 ] || usage; install_unit ;;
*) usage ;;
esac
