#!/bin/sh
# Copy this repo's Claude Code sessions (*.jsonl) into cs370_plant_feeder/transcripts/jim/.
# That folder is gitignored: the copies are for Canvas only, never commit them (CLAUDE.md).
# Files are copied as they are (cp -p, same name). Nothing is ever deleted or overwritten with
# an older copy: a file is copied only if it is missing here or newer in ~/.claude/projects.
# (macOS cp has no -u, so the loop does what cp -u would.)
set -eu

repo=$(git rev-parse --show-toplevel)
dest="$repo/cs370_plant_feeder/transcripts/jim"

# Claude Code names a project's folder after its path with every non letter/digit turned into
# '-': /Users/a.b/My Repo -> -Users-a-b-My-Repo
name=$(printf '%s' "$repo" | sed 's/[^A-Za-z0-9]/-/g')
src="$HOME/.claude/projects/$name"

echo "session folder: $src"
if [ ! -d "$src" ]; then
    echo "no session folder for this repo (no Claude Code sessions here yet?): nothing copied"
    exit 0
fi

mkdir -p "$dest"
copied=0
for f in "$src"/*.jsonl; do
    [ -e "$f" ] || continue
    out="$dest/$(basename "$f")"
    if [ ! -e "$out" ] || [ "$f" -nt "$out" ]; then
        cp -p "$f" "$out"
        echo "copied $(basename "$f")"
        copied=$((copied + 1))
    fi
done
echo "$copied file(s) copied to $dest"
