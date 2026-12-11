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
EVALUATION.md. Before the soak we ran a full fault trial on
the Pi (killing the sampler, unplugging the Uno, rebooting), and everything recovered on its own.
What I'd do differently: get the hardware running earlier, so we'd have had time to repeat each
fault many more times and to finish the real pump together.

## Where Claude worked well, and where it didn't

It was strongest on systems plumbing (fork/exec/reap, `signalfd` shutdown, restart backoff,
non-blocking heartbeat pipes, `/proc` readers), all in small tested commits, and at spotting risks
I hadn't thought of, like the hub's log replay outlasting the 5 s heartbeat timeout (Episode 8).
It was weakest when unchecked: drafts sometimes claimed more than the evidence showed (so "no
invented measurements" went into CLAUDE.md and I checked every number), and left alone it planned
big PRs and extra machinery I had to cut back to small, plain changes.

## Where it was most and least reliable against real hardware

Most reliable when it had real evidence in front of it: a photo of the wiring (it spotted the wire
in pin 8 instead of 7), `plant.log`, `uptime` and `get_throttled` output. Least reliable when it
reasoned about hardware it couldn't see: it called a floating A0 pin a working sensor, and
predicted the probe's polarity backwards from "most modules" (Episodes 1–3). Hardware facts had
to come from my own measurements.

## A bug the agent introduced that I caught

For the supervisor's start order (PR #19), Claude Code planned to check that pumpd was ready by
connecting to its Unix socket. pumpd accepts exactly one client and treats that connection as the
hub's safety link, so the supervisor's test connection could have taken the hub's slot or looked
like the hub to pumpd. I caught it reviewing the plan against `docs/pumpd.md` before any code was
written, and it was changed to read `/proc/net/unix` and wait for the socket to be listening
without connecting. Our tests would likely not have caught it, because they don't race the hub
against the supervisor for that slot.

## Bugs caught

- Unplugged probe looked like dry soil and would have triggered watering (now blocked on exact 0).
- Pump inside the hub: a hub crash left the relay ON (fixed by moving pump control to `pumpd`).
- Startup heartbeat timeout too short for log replay on a Pi 3 (separate 30 s startup timeout).
- A transcript committed to the public repo (removed with `git rm --cached`; now gitignored).

## Still open

The relay is simulated, the `CFG_ENG_*` thresholds are uncalibrated, and if `pumpd` itself hangs,
only hardware (a relay that fails OFF) can protect the plant. That has not been verified on the bench.
