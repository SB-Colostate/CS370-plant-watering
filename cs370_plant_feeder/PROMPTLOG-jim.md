# PROMPTLOG.md — Jim Guadagnoli

Annotated episodes of working with the AI agent. Final submission needs 6–10, including:
one revised plan, one rejected diff, one tool-output debugging loop with real hardware evidence,
and one review of Sam's work.

> Note: Episodes 1–4 happened in a Claude chat session with desktop control during M2 bring-up,
> not a Claude Code CLI session, so they do not appear in my .jsonl transcripts.
> Episodes from M3 on are from Claude Code sessions (in my `.jsonl` transcripts on Canvas) and
> from Claude chat sessions I used to plan and review those Claude Code sessions.

---

## Episode 1: Floating pin read as sensor data (hardware-evidence debugging loop)
**Date:** 2026-10-28 · **Milestone:** M2
**What I asked:** Check that the Uno soil sketch was uploaded and reading correctly.
**What the agent did:** Opened the Serial Monitor, saw `SOIL,446 … 438 … 409`, and reported that
the soil sensor was "wired correctly and the Uno is reading it."
**What was wrong:** Nothing was plugged into the Uno except USB. A0 was floating, and the
"readings" were electrical noise drifting downward.
**How it was caught:** I told it I had no sensors connected. It corrected itself and explained floating inputs.
**Lesson / rule added:** A changing number is not proof of a sensor. The test is a *controlled change*
(air vs. water) with known wiring. Added "no hardware conclusion without a measurement" to CLAUDE.md.

## Episode 2: Wrong header pin caught from a photo
**Date:** 2026-10-28 · **Milestone:** M2
**Evidence:** Photo of the Uno with the soil sensor wired.
**What happened:** The agent was given the photo and noticed the red (V) wire was in pin 8,
not pin 7 (the Uno's digital header has a gap between 7 and 8), and that the ground wire might be
in AREF instead of GND. I confirmed GND and moved red to 7.
**Lesson:** Photos are evidence; the agent is useful at checking wiring *from a photo*, not from my description.

## Episode 3: Sensor polarity predicted backwards
**Date:** 2026-10-28 · **Milestone:** M2
**What happened:** The agent told me to expect ~900–1023 in dry air, dropping when wet (typical
of bare resistive probes). My module has an on-board transistor (Q1). It read **0 dry** and **rose
when touched or wet**. The agent revised once it saw `SOIL,0` and the board markings.
**Lesson:** Calibration direction must come from my own measurements, not the agent's
"most modules" assumption. Dry/wet calibration points are now part of the design (DESIGN.md §5).

## Episode 4: Architecture shortcut I'm walking back (revised plan)
**Date:** 2026-10-28 · **Milestone:** M2
**What happened:** To get both sensors alive fast, the agent proposed putting the HC-SR04 on the
Uno too, so the Pi just reads one USB serial stream. It worked (`SOIL,0,DIST,9.4`). After reading
the project PDF, the plan changed: sensors should enter the Pi through the kernel and the
mechanisms must live on the Pi, so for M3 the HC-SR04 moves to Pi GPIO (with divider) and the
Uno is only the soil ADC.
**What changed:** DESIGN.md §1 hardware decision; firmware will drop the ultrasonic code.

---

## Episode 5: Startup-order diff changed before it went in (rejected/modified diff)
**Date:** 2026-12-05 · **Milestone:** M5 · **PR:** #19 (`jim/supervisor-start-order`)
**What I asked:** Have the supervisor start pumpd → hub → sampler in order, each waiting until
the one before is ready.
**What the agent proposed:** Wait for readiness by *connecting* to each child's Unix socket.
**Why I didn't take it:** pumpd only accepts one client and treats the hub connection as the
safety link (hub silence → relay OFF). A test connection from the supervisor could take that slot
or look like the hub to pumpd. The plan was changed to read `/proc/net/unix` and wait for the
socket to be *listening*, without connecting, with a bounded wait that is logged and never
skipped.
**Lesson:** The agent's "obvious" readiness check was fine in general but wrong for *our*
protocol. Reviewing the plan against pumpd's rules (docs/pumpd.md) before code saved a bug that
the tests probably wouldn't have caught.

## Episode 6: Reviewing Sam's PR #4 (review of partner's work)
**Date:** 2026-11-22 · **Milestone:** M4
**What I did:** Used Claude to clone and build Sam's PR #4 (~6,500 lines, 34 files: watering
engine, in-hub pump, simulators), run its tests, and check it against CLAUDE.md and the course
guide. I checked each finding before it went into my review.
**What we found:**
- The resistive probe reads 0 both dry and unplugged, but the engine only checked the 1023 rail,
  so an unplugged probe would look bone dry and trigger watering. (Now blocked on an exact 0,
  `it_engine.sh` #4.)
- Pump control inside the hub meant a hub crash left the relay ON. This led to pump control moving
  into its own process, `pumpd`, with the hub-silence cutoff.
- A lockout had no way to be cleared yet (Sam added `plantctl ack` in PRs #9/#10) and one
  integration test was timing-sensitive.
- What the PR did well: clean build, unit tests passing, simulation clearly labelled, constants
  in `config.h`, and a solid engine design that the rest of the project was built around.
**What I rejected from the AI side:** an early draft of my review was too long and too blunt in
tone for a teammate. I had it check every point against the actual diff and tests, keep only what
was useful, and suggest splitting the PR into smaller ones (filters first) so it was easier to
review. Sam took the points on board: the probe check, `pumpd` and `plantctl ack` all landed.
**Lesson:** The AI is good at reading a big diff fast, but the review is mine, so every point was
checked against the repo first and written to help, not to criticize.

## Episode 7: "Did the soak die?" (debugging with hardware evidence)
**Date:** 2026-12-09 · **Milestone:** M5
**What happened:** My SSH session to the Pi dropped right after `tools/soak.sh start` and I
assumed the soak had shut down. Instead of guessing, I had Claude walk me through reading the
evidence on the Pi: `find` for `plant.log`, `tail`, `uptime`, `vcgencmd get_throttled`.
**Evidence:** `up 2 days, 2:01` (no reboot), `throttled=0x0` (no undervoltage), `up_s=179700`,
`restarts=0`, same PIDs 2032–2040 as at the start, flat RSS.
**Conclusion:** Nothing had died. The soak runs as a systemd user unit, so losing SSH didn't
touch it; only my network/Tailscale session dropped. The soak went on to 74 h 59 min.
**Lesson:** Read the device's own logs before concluding anything. The same check on Dec 10
also showed the planned T0+20h Uno-unplug fault was never done (no `note`/`fault` line,
`since_valid_ms` ≤ 1,059), so EVALUATION.md reports it as not performed instead of claiming it.

## Episode 8: Compressing the M5 roadmap into one night (revised plan)
**Date:** 2026-12-05/06 · **Milestone:** M5
**Original plan:** ~25 small PRs across tracks (heartbeat, supervisor, soak log, log rotation,
fd-leak check, crash-trial script, boot service, GPIO, calibration).
**Revised plan:** To start the 48 h soak the next day, I cut it to what the soak needed:
heartbeat helper, supervisor skeleton, restarts with backoff, start order, hub and sampler
heartbeats, watchdog, soak log, systemd unit + runbook, plus the read-only `plantweb` page added to
the supervisor *before* the soak so it was soaked too. Deferred: log rotation (48 h at 1 line/min
is ~2–5 MB), fd-leak test, crash-trial script, GPIO.
**AI pushback I kept:** Claude flagged that the hub replays the whole log at start, which on a
Pi 3 could take longer than the 5 s heartbeat timeout and get it killed in a loop. We added a
separate 30 s startup timeout, marked as an estimate until measured on the Pi.
**Outcome:** The soak started Dec 7 15:43 and ran 74 h 59 min with 0 restarts and 0 hangs.
