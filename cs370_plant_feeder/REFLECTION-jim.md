# REFLECTION.md — Jim Guadagnoli

## How the project went

We built a fault-aware plant waterer on a Raspberry Pi 3: an Uno reads a resistive soil probe and
an HC-SR04, and the Pi runs a sampler, a hub with a crash-consistent append-only log, a watering
engine, pump control in its own process (`pumpd`), a read-only status page, and a supervisor that
restarts children and kills hung ones. The highlight was the final soak: 74 h 59 min on the Pi
with the real sensors, 0 restarts, 0 hangs, flat memory, ~0.27 % total CPU and 0 bad frames.

The hardest part wasn't the code, it was working across two locations: I had the hardware in
person and Sam worked remotely, so a lot of his work had to be built and tested without the real
sensors. Splitting ownership clearly (me: hardware, sampler, store, hub, supervisor, soak; Sam:
watering engine, pumpd, ACK, docs and the evaluation draft), setting up Tailscale so Sam could
reach the Pi, and moving to small PRs that we each reviewed made it work well. Sam's engine and
pumpd are what make the system fault-aware, and his store benchmark is the basis of §5 in
EVALUATION.md. What I'd do differently: get the hardware
running earlier, so there was time for full fault trials. We did kill the sampler, unplug the Uno
and reboot the Pi in practice runs right before the soak, and all of it recovered on its own, but
power pulls and 20-trial timing didn't fit, and EVALUATION.md says so.

## Where Claude worked well

- **Systems plumbing.** fork/exec/reap, `signalfd` shutdown, restart backoff, non-blocking
  heartbeat pipes and `/proc` readers came out clean and tested, in small commits.
- **Plans before code.** Having Claude Code write a plan, reviewing it, and only then letting it
  write code caught design problems early (Episode 5: the socket-connect readiness check).
- **Spotting risks I hadn't thought of.** The hub log replay vs. the 5 s heartbeat timeout
  (Episode 8), and the probe reading 0 when unplugged (Episode 6).
- **Reading evidence.** Going through `plant.log`, `uptime` and `get_throttled` instead of guessing
  (Episode 7).

## Where it didn't

- **Hardware assumptions.** It called a floating A0 pin a working sensor and predicted the probe's
  polarity backwards (Episodes 1, 3). Hardware facts have to come from my own measurements.
- **Overconfidence and over-claiming.** Drafts sometimes stated things the evidence didn't support,
  so I made "no invented measurements" a CLAUDE.md rule and checked every number myself.
- **Scope creep.** Left alone it planned big PRs and extra machinery (e.g. a complex
  transcript-saving hook); I had to keep cutting it back to small, plain changes.

## Bugs caught

- Unplugged probe looked like dry soil and would have triggered watering (now blocked on exact 0).
- Pump inside the hub: a hub crash left the relay ON (fixed by moving pump control to `pumpd`).
- Readiness check that would have taken pumpd's single client slot (fixed before merge, #19).
- Startup heartbeat timeout too short for log replay on a Pi 3 (separate 30 s startup timeout).
- A transcript committed to the public repo (removed with `git rm --cached`; now gitignored).

## Still open

The relay is simulated, the `CFG_ENG_*` thresholds are uncalibrated, and if `pumpd` itself hangs,
only hardware (a relay that fails OFF) can protect the plant. That has not been verified on the bench.
