# CS370 Plant Watering Project: Team Rules

## Project purpose

Build a Raspberry Pi device that uses at least two physically distinct, cooperating sensors to support unattended plant watering and observable fault handling.

A soil moisture probe says whether the plant needs water; an ultrasonic reservoir gauge says whether water is available and whether a watering actually drew water. Both feed every watering decision and the check after it.

## Hardware as built (see `DESIGN.md` §5, §10, §11)

* Raspberry Pi 3 (the M1 memo said Pi 5; budget).
* Arduino Uno R3 from the ELEGOO kit as a USB ADC: it reads both sensors and sends `SOIL,<0-1023>,DIST,<cm>` once a second. It makes no decisions.
* Resistive soil probe from the kit (S → A0, powered from D7 only while reading).
* HC-SR04 ultrasonic level gauge on the Uno (Trig D9, Echo D10) in place of the HALJIA float switch. If it ever moves to Pi GPIO, the echo pin needs a 1k/2k divider (Pi GPIO is 3.3 V, not 5 V tolerant).
* Pump on order: until it arrives, watering is **simulated** (`pump.sim` file) and must be labeled as simulated.
* Still on hand, unused: capacitive probe, float switch, solenoid valves, TIP120s, relay. Loads are switched through a TIP120 or the relay with flyback diodes, never from a GPIO pin. Wire with power off.

## Hard constraints

* The Raspberry Pi is the primary project platform (Pi 3 as built).
* The systems core must use the C standard required by the course and compile cleanly with `-Wall -Wextra -Werror`.
* At least two physically distinct sensors must cooperate in the same system behavior.
* The soil probe and the reservoir level gauge must both contribute to watering decisions.
* Do not reduce the project to a single soil moisture threshold that directly turns on the pump.
* The shipped product must not depend on an LLM or hosted or pretrained model.
* The product makes no network calls except serving its own LAN interface, and must keep watering correctly with the network unplugged.
* Every daemon must be supervisable: clean exit codes, no orphaned file descriptors across restarts, and a heartbeat the supervisor can check.
* If the controller or actuator process dies or hangs, the actuator output must end up OFF. Water must never be left running because a process crashed.
* Hardware failures and system call failures must have explicit error handling where applicable.
* When the software cannot establish that watering is safe, the pump and valve should default to OFF.
* Pump runs are hard-capped at 10 minutes (`CFG_PUMP_CAP_MS`): pump control in `pumpd` enforces it and also switches the pump OFF after `CFG_PUMP_HUB_TIMEOUT_MS` without a message from the hub; the supervisor does not track the cap (it never touches the relay). Never remove or raise the cap without both partners agreeing; tests may lower it but must say so.
* Never invent measurements, passing tests, hardware behavior, transcripts, commits, or completed features.

## Architecture (as built)

Mechanisms D (custom storage) and E (multi-process with IPC and supervision).

* `sampler` reads the Uno and sends one datagram per reading to `hub` over `hub.sock` (Unix datagram socket).
* `hub` appends to the log (`src/store`: append-only `plant.plog`, CRC, crash recovery) and runs the watering engine (`src/analysis`) through `src/hub/water.c`.
* Pump control (`src/actuator/pump.c`) enforces the 10-minute cap and its own hub-silence cutoff. `pumpd` runs it as a separate process, the only one that writes the relay; the hub talks to it through `src/hub/pumplink.c` (ALIVE every 500 ms, START/STOP, `PUMP_UNAVAILABLE` block while it is not connected, `WATER_END` record with the measured runtime). Outstanding (hardware): pumpd killed or hung leaves the relay latched until a fail-OFF relay circuit is verified.
* The engine waters only when the soil has been dry for the dwell time, the tank is above reserve, both sensors are fresh, and the rate limit and daily cap allow it. After each watering it compares tank drop and soil rise; faults lock out until a person acknowledges.
* Lockouts and limits survive restarts: the hub replays the whole log at startup.
* `plantweb` (`src/web`): a read-only status page on the LAN (`CFG_WEB_PORT` 8370, `docs/plantweb.md`). It reads the log incrementally and `plant.log`, never writes anything and never talks to the hub or pumpd; lockouts are still cleared only with `plantctl ack`. One page, no JavaScript, nothing loaded from outside. Its engine state copies the rules of `plantctl status` (`engine_status`, Sam's) into `src/web/webstate.c`.
* Supervisor (`src/supervisor`): starts pumpd, hub, sampler and plantweb in that order (the hub once `pumpd.sock` is listening and the sampler once `hub.sock` is bound, checked in `/proc/net/unix` so a stale socket file doesn't count; after `CFG_START_WAIT_MS` it logs that it is still waiting, and never starts the next one early; plantweb, which needs no socket, right after the sampler). Only the first start is ordered: a restart doesn't wait and doesn't restart the others. It prints their stderr with a timestamp and name, logs how each exits, and restarts a child that exits after a backoff delay (`CFG_BACKOFF_MIN_MS` 1 s doubling to `CFG_BACKOFF_MAX_MS` 60 s, back to 1 s after `CFG_STABLE_UPTIME_MS` of uptime). On SIGTERM/SIGINT it cancels pending restarts and stops them all (SIGKILL after `CFG_STOP_GRACE_MS`). Heartbeat watchdog: every child gets a pipe as `--heartbeat-fd 3`; a child with no first heartbeat within `CFG_HEARTBEAT_STARTUP_MS` (30 s, UNMEASURED: covers the hub's log replay) or none for `CFG_HEARTBEAT_TIMEOUT_MS` (5 s) after that is logged `HUNG` with its last heartbeat line, SIGKILLed and restarted with the backoff. Soak log: every `CFG_STATUS_PERIOD_MS` (1 min) a key=value status line per process (RSS, CPU, latest heartbeat) goes to `DIR/plant.log`, plus a line for each start, exit, HUNG kill and restart (EVALUATION.md §2). It never touches the relay. SIMULATED only: pumpd's `--sim` relay.
* Not built: GPIO relay backend.

## Development rules

* Inspect existing code before changing it.
* Make small, reviewable changes.
* Compile with warnings treated as errors.
* Test error paths as well as normal paths.
* Record real hardware evidence when debugging.
* Do not weaken a test simply to make it pass.
* Keep hardware specific pin numbers, thresholds, timing values, and calibration values centralized rather than scattered through the code.
* Do not claim a threshold, timing value, or calibration constant is correct until it has been measured on the actual hardware.
* Do not claim a feature or failure recovery behavior works until it has been tested.
* Preserve genuine raw Claude Code `.jsonl` sessions when they exist. Never fabricate a transcript. Each partner copies their own sessions into `transcripts/<name>/` at every milestone. That folder is gitignored and goes to Canvas only: the repo is public and raw transcripts hold personal account details. Never commit or push a transcript.
* Multi file or algorithmic changes: plan first and wait for approval.
* Commit only from a green state. Message format: `M<n>: <what>`.

## Build and test

Run from the repo root (target: Pi, gcc 14, aarch64; so far run on x86_64 Kali WSL2, gcc 14):

* `make` builds `build/bin/{hub,sampler,plantctl,pumpd,supervisor,plantweb}`.
* `make test` runs every unit test (`tests/test_*.c`) and integration script (`tests/it_*.sh`). All simulated; no hardware needed. `it_plantctl_events.sh` and `it_plantweb.sh` need `flock` (util-linux); `it_plantweb.sh` and `it_supervisor.sh` need `curl`.
* Sanitizers on x86_64: `make BUILD=build-san EXTRA_CFLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all" test`.
* `make asan` rebuilds into `build-asan/` with UBSan and runs the same tests under valgrind memcheck. GCC's ASan cannot run on the stock Pi kernel (39-bit VA); see the Makefile. Needs `sudo apt install valgrind`.
* Live run: `build/bin/hub &` then `build/bin/sampler [-D /dev/serial/by-id/...]` (data in `~/plant-data`). Inspect with `build/bin/plantctl status` and `build/bin/plantctl tail N`. `hub -t` = short engine timings, tests only. `hub --heartbeat-fd N` writes one line a second to fd N once it is ready (`hub pid= received= rejected= records= syncs= max_sync_us= phase=`), e.g. `build/bin/hub --heartbeat-fd 3 3>hb.txt`; tested by `tests/it_hub_heartbeat.sh`. `sampler --heartbeat-fd N` does the same (`sampler pid= frames_ok= bad_frames= sent= send_drops= since_valid_ms=`), also while it waits for the first frame; tested by `tests/it_sampler_heartbeat.sh`. The supervisor passes `--heartbeat-fd 3` to every child.
* Status page: `build/bin/plantweb [-d DIR] [-p PORT] [--heartbeat-fd N]`, then open `http://<pi-ip>:8370/`. Read-only; tested by `tests/it_plantweb.sh`.
* Supervisor: `build/bin/supervisor --sim [-d DIR] [--web-port N]` starts `pumpd`, `hub`, `sampler` and `plantweb` (on port N, default 8370) from its own directory, logs their stderr as `<time> [name] line`, starts them in order (pumpd, hub, sampler, plantweb), and restarts any that exit, with backoff. Ctrl-C or SIGTERM stops them all. `-t` = short backoff (100 ms to 1 s), a 1 s start wait, heartbeat timeouts of 2 s (4 s before the first) and a soak log status round every 1 s, tests only (the start line in `plant.log` says `test_timings=1`). A child killed for a missing heartbeat is logged `<name> HUNG (no heartbeat for N ms) -> SIGKILL; last heartbeat N ms ago: <line>`. Tested by `tests/test_backoff.c`, `tests/test_sockready.c` and `tests/it_supervisor.sh`.

Not implemented yet, so no commands: soak test, power-pull trials.

Do not invent build or test commands for functionality that has not yet been implemented.

## Ownership

* Samuel Berman: watering engine (`src/analysis`), `src/hub/water.c`, pump control and `pumpd` (`src/actuator`, `src/pumpd`), `plantctl status` / `ack`.
* Jim Guadagnoli: hardware and Uno firmware, sampler, storage (`src/store`), hub receive path (`src/hub/hub.c`, `src/common/msg.h`), supervisor, status page (`src/web`), calibration.
* Both: Pi testing, the soak, evaluation.

The agent edits outside the current session owner's area only when told explicitly, and those changes are documented for the other partner's review.

Both partners should understand the integrated system and review work across the ownership boundary.