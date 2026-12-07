# Transcript handling

The course project requires genuine raw Claude Code `.jsonl` session files at the applicable milestones.

If no qualifying Claude Code session exists, do not manufacture, retype, convert, or rename another conversation to imitate one.

When genuine Claude Code sessions are created, preserve the raw project-specific `.jsonl` files as required by the course instructions.

## Saving your sessions (Jim)

1. Stop Claude Code deleting old sessions (it removes them after 30 days by default). In
   `~/.claude/settings.json` set, for example, `"cleanupPeriodDays": 365`.
2. At the end of each session, from the repo root run `tools/save_transcripts.sh`. It copies this
   repo's `.jsonl` files from `~/.claude/projects/` into `transcripts/jim/` unchanged, and prints
   the folder it used. It never deletes anything.
3. Upload the files in `transcripts/jim/` to Canvas.
4. Never commit them. `transcripts/jim/` and `transcripts/sam/` are gitignored because the repo
   is public and the raw files hold personal account details. Check `git status` before a commit.
