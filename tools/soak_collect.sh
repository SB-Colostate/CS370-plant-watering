#!/bin/sh
# soak_collect.sh: copy the evidence of a soak run into
# cs370_plant_feeder/docs/evidence/soak-<date>/ (cs370_plant_feeder/docs/soak.md, step 7).
#
# READ-ONLY towards the data dir: it only copies files out of it (cp -p), runs plantctl
# status / tail, which use the store's read-only reader, and asks plantweb (read-only too) for
# its page. It never runs git add or commit, and it refuses to write into an evidence folder that
# already exists.
#
# plant.plog is copied too, but .gitignore keeps docs/evidence/soak-*/plant.plog out of git
# (about 10 MB of binary, public repo): it goes to Canvas with the transcripts if needed.
#
# usage: tools/soak_collect.sh [-d DATA_DIR] [-n NAME]
#   -d  data dir (default ~/plant-data)
#   -n  folder name under docs/evidence (default soak-YYYY-MM-DD, today)
set -eu

die() { echo "soak_collect: $*" >&2; exit 1; }
usage() { echo "usage: $0 [-d DATA_DIR] [-n NAME]" >&2; exit 1; }

repo=$(cd "$(dirname "$0")/.." && pwd)
data="$HOME/plant-data"
name="soak-$(date +%F)"
while getopts d:n: opt; do
    case $opt in
    d) data=$OPTARG ;;
    n) name=$OPTARG ;;
    *) usage ;;
    esac
done
shift $((OPTIND - 1))
[ $# -eq 0 ] || usage
case $name in */* | .* | "") die "bad folder name: $name" ;; esac

out="$repo/cs370_plant_feeder/docs/evidence/$name"
[ -d "$data" ] || die "no data dir $data"
[ -f "$data/plant.log" ] || die "no $data/plant.log (has the supervisor run with -d $data?)"
[ ! -e "$out" ] || die "$out already exists; not overwriting it (use -n NAME)"
plantctl="$repo/build/bin/plantctl"
[ -x "$plantctl" ] || die "no $plantctl: run make first"

if command -v systemctl >/dev/null 2>&1 && systemctl --user is-active --quiet plant-supervisor 2>/dev/null; then
    echo "soak_collect: WARNING: plant-supervisor is still running; plant.log may grow while it is copied"
fi

mkdir -p "$out"

# The logs themselves (plant.log.practice too, if the practice log was put aside).
cp -p "$data/plant.log" "$out/"
[ ! -f "$data/plant.log.practice" ] || cp -p "$data/plant.log.practice" "$out/"
if [ -f "$data/plant.plog" ]; then cp -p "$data/plant.plog" "$out/"; else echo "no plant.plog" >"$out/MISSING-plant.plog"; fi

# What the store says (read-only reader). Their exit codes are recorded, not hidden.
rc=0; "$plantctl" -d "$data" status >"$out/plantctl-status.txt" 2>&1 || rc=$?
echo "(plantctl status exit $rc)" >>"$out/plantctl-status.txt"
rc=0; "$plantctl" -d "$data" tail 200 >"$out/plantctl-tail.txt" 2>&1 || rc=$?
echo "(plantctl tail 200 exit $rc)" >>"$out/plantctl-tail.txt"

# The supervisor's stderr for the whole unit, from the journal.
if command -v journalctl >/dev/null 2>&1; then
    rc=0; journalctl --user -u plant-supervisor --no-pager -o short-iso >"$out/journal.txt" 2>&1 || rc=$?
    echo "(journalctl --user -u plant-supervisor exit $rc)" >>"$out/journal.txt"
else
    echo "journalctl not found" >"$out/journal.txt"
fi

# The status page. plantweb runs only under the supervisor, so after the stop the page comes
# from the copy saved at the end of the run (soak.md step 6.5). page-source.txt says which.
web_port=8370 # CFG_WEB_PORT
rc=0; curl -s -m 5 "http://localhost:$web_port/" >"$out/page.html" 2>/dev/null || rc=$?
if [ "$rc" -eq 0 ] && [ -s "$out/page.html" ]; then
    echo "page.html: the live page from localhost:$web_port at $(date)" >"$out/page-source.txt"
elif [ -f "$HOME/plant-page.html" ]; then
    cp -p "$HOME/plant-page.html" "$out/page.html"
    echo "page.html: ~/plant-page.html, saved at the end of the run (live page not reachable: curl exit $rc)" >"$out/page-source.txt"
else
    rm -f "$out/page.html"
    echo "no page.html: plantweb not reachable (curl exit $rc) and no ~/plant-page.html" >"$out/page-source.txt"
fi

# What tools/soak.sh wrote at T0 and during the run (start, check, fault-*, note, end), if any.
for f in soak-T0.txt soak-notes.txt; do
    [ ! -f "$HOME/$f" ] || cp -p "$HOME/$f" "$out/"
done

# Which code, and the machine.
{
    echo "collected: $(date)"
    echo "commit: $(git -C "$repo" rev-parse HEAD 2>&1)"
    echo "branch: $(git -C "$repo" rev-parse --abbrev-ref HEAD 2>&1)"
    echo "git status --short (empty = no local changes):"
    git -C "$repo" status --short 2>&1
} >"$out/commit.txt"
{
    uname -a
    uptime
    df -h "$data"
} >"$out/system.txt" 2>&1

# Counts from the soak log, to start from (EVALUATION.md §2 says what each field means).
{
    echo "first line: $(head -n 1 "$data/plant.log")"
    echo "last line:  $(tail -n 1 "$data/plant.log")"
    for k in start status exit hung restart; do
        echo "kind=$k lines: $(grep -c " kind=$k " "$data/plant.log" || true)"
    done
    echo "test_timings=1 start lines (runs that don't count): $(grep -c ' kind=start .* test_timings=1 ' "$data/plant.log" || true)"
} >"$out/summary.txt"

echo "soak_collect: wrote $out:"
ls -l "$out"
echo "soak_collect: READ the files before committing anything: the repo is public and paths show"
echo "  your username and hostname. plant.plog is gitignored (Canvas with the transcripts if"
echo "  needed). Commit the rest by name, never git add -A."
