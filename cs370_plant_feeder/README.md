# Fault Aware Self Watering Plant System

CS370 Operating Systems term project · Samuel Berman, Jim Guadagnoli

A Raspberry Pi waters a potted plant only when the soil is dry, and checks every watering with
two sensors: did the soil get wetter, and did the water level in the tank go down? If the answer
doesn't make sense (the pump ran but the tank didn't drop, or the tank dropped but the soil stayed
dry), it stops and locks out until a person looks at it. Details: `DESIGN.md` (§11 lists what
changed since M2), `PROBLEM.md`, `docs/engine-hub-integration.md`, `docs/pumpd.md`.

> **Status (Dec 2026).** The pump is **simulated**: pump control drives a file (`pump.sim`) instead
> of a relay. Every `CFG_ENG_*` threshold in
> `src/common/config.h` marked `UNMEASURED` is a placeholder until calibrated on the real pot.
> The steps below were developed on x86_64 Linux (Kali WSL2, gcc 14) and run on the Pi 3 (Raspberry
> Pi OS 64-bit, kernel 6.18, aarch64), where the full system ran a **75-hour soak** (Dec 7–10, 2026;
> `docs/evidence/soak-2026-12-10/`, results in `EVALUATION.md`).

### What works now, and what is still waiting

| Works now (tested on x86_64 with the simulated pump; `make test` passes) | Waiting on integration (Jim's areas, or both of us) |
|---|---|
| Uno → `sampler` → `hub` → `plant.plog` pipeline. This part also ran on the Pi at M3 (Oct 29). | **Supervisor** (M5): restarts, heartbeat watchdog, soak log. Ran 75 h on the Pi with the real Uno (Dec 7–10), 0 restarts. Restart trials on the Pi not run. |
| Store: CRC records, torn-tail recovery, batched and durable syncs | **GPIO relay backend** for pump control. Only the simulated relay (`pump.sim`) exists. |
| Watering engine: blocks, dry dwell, verification with both sensors, lockouts, restart replay | **Fail-OFF relay**: if `pumpd` is killed or hangs, the relay keeps its last state. Not safe unattended until a relay that goes OFF when control is lost is verified on hardware. |
| Pump control in `pumpd`, its own process: 10-minute cap, hub-silence cutoff; the hub talks to it over a socket and never touches the relay | Power-pull, Uno-unplug and pump-cap trials on the Pi (the 48 h soak itself is done) |
| `plantctl status` / `tail`; `ack` in open PRs #9 and #10 | Calibrating every `UNMEASURED` threshold on the real pot and tank (both of us) |

The whole system (supervisor, hub with the engine, `pumpd --sim`, sampler, plantweb) ran on the Pi
for the soak. Only the relay is still simulated.

## Hardware as built

| Part | What it does | Connection |
|---|---|---|
| Raspberry Pi 3 | runs everything below | Raspberry Pi OS (64-bit) |
| Arduino Uno R3 (ELEGOO kit) | USB ADC for both sensors; no decisions | USB to the Pi (`/dev/serial/by-id/...`, 9600 baud) |
| Resistive soil probe (kit) | soil moisture, raw 0–1023 | S → A0, V → D7 (powered only while reading), G → GND |
| HC-SR04 ultrasonic | distance to the water surface | VCC → 5V, GND, Trig → D9, Echo → D10 (on the Uno, 5 V: no divider) |
| Pump + relay | **on order; simulated** | — |

The Uno sends one line per second: `SOIL,<0-1023>,DIST,<cm>`.

## From a clean Pi

0. Set up the Pi:
   - Flash **Raspberry Pi OS (64-bit)** with Raspberry Pi Imager. In Imager's settings set the
     hostname (ours is `plantpi`), a user, Wi-Fi, and **enable SSH**.
   - Boot, then `ssh <user>@<hostname>.local`.
   - Optional remote access (we used it so both partners could reach the Pi):
     `curl -fsSL https://tailscale.com/install.sh | sh && sudo tailscale up`, then
     `ssh <user>@<tailscale-ip>` from any device on the tailnet.
   - Use a proper 5 V 2.5 A supply; check `vcgencmd get_throttled` prints `0x0`.
1. Packages (compiler, make, `flock` for the tests):
   ```sh
   sudo apt update
   sudo apt install build-essential git util-linux
   ```
2. Flash the Uno with `arduino/soil_uno/soil_uno.ino` (Arduino IDE, or `arduino-cli`), and wire it
   as in the table.
3. Get the code and build:
   ```sh
   git clone https://github.com/SB-Colostate/CS370-plant-watering.git
   cd CS370-plant-watering
   make            # build/bin/hub, sampler, plantctl, pumpd
   make test       # unit tests and integration scripts (all simulated, no hardware needed)
   ```
   `make asan` runs the same tests under UBSan and valgrind (`sudo apt install valgrind`). GCC's
   ASan doesn't run on the stock Pi kernel; see the Makefile.
4. Find your Uno's serial device. `CFG_SERIAL_DEV` in `src/common/config.h` is **our** Uno's id; on
   another board pass `-D` instead:
   ```sh
   ls /dev/serial/by-id/
   ```
5. Check the sensors without the hub (prints readings, sends nothing):
   ```sh
   build/bin/sampler -p -D /dev/serial/by-id/<your-uno>
   ```

## Running it

Data goes to `~/plant-data` by default (`-d DIR` to change). Run everything as the **same user**:
the hub's socket is owner-only.

```sh
build/bin/hub &                                   # log, watering engine, simulated pump
build/bin/sampler -D /dev/serial/by-id/<your-uno> &
build/bin/plantctl status                         # sensors, engine phase, blocks, lockout, last watering
build/bin/plantctl tail 30                        # last 30 log records
```

`hub -t` uses short engine timings (seconds instead of minutes): **tests only**.

If the engine locks out (`plantctl status` shows `lockout: <REASON>`), fix the cause, then:
```sh
build/bin/plantctl ack <REASON>
```
It waits for the hub to save the acknowledgement and exits 0, or says why not (no lockout, a
different lockout, hub not running, no confirmation). `plantctl ack` is in PR #10, not merged yet.

The hub needs `pumpd` to water: start `build/bin/pumpd --sim -d DIR` first (the supervisor does this
for you). Without it the engine is blocked with `PUMP_UNAVAILABLE`. pumpd switches the pump OFF when
it starts, when the hub's connection drops (hub stopped or killed), and after 5 s without a message
from the hub (hub hung). If pumpd itself is killed or hangs the relay keeps its last state: only the
supervisor and a fail-OFF relay circuit cover that (outstanding, hardware).

## Layout

| Path | What |
|---|---|
| `src/store/` | append-only log `plant.plog`: 32-byte records with CRC, crash recovery (mechanism D) |
| `src/sampler/` | reads the Uno, sends datagrams to the hub |
| `src/hub/` | receives samples, writes the log, runs the engine (`water.c`) |
| `src/analysis/` | watering engine: filters, blocks, dry detection, verification, lockouts, restart replay |
| `src/actuator/` | pump control: 10-minute hard cap, hub-silence cutoff, simulated relay |
| `src/pumpd/` | pump control as its own process; the hub sends it START/STOP over a socket (`docs/pumpd.md`) |
| `src/plantctl/` | read-only status and log viewer; `ack` (PR #10) |
| `tests/` | unit tests (`test_*.c`) and integration scripts (`it_*.sh`) |
| `arduino/`, `tools/` | Uno firmware; M2 bring-up script (Python, not part of the product) |

## Run it for real (soak)

The 48-hour soak runs everything under the supervisor as a systemd user service, pump SIMULATED:
`docs/soak.md` (quick path: `tools/soak.sh install`, `preflight`, `practice`, `start`, and at the
end `tools/soak.sh end`, which stops the unit and collects the evidence folder). Ran on the Pi
Dec 7–10, 2026 for 74 h 59 min. Afterwards: `systemctl --user disable plant-supervisor`.

## Not built yet

The GPIO relay backend, power-pull trials. No commands are listed for them on purpose.
