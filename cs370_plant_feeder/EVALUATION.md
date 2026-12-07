# EVALUATION.md — Fault Aware Self Watering Plant System

> **DRAFT (2026-12-04).** Three kinds of results are kept apart, and each one is labelled:
> - **[Pi]**: measured on the Raspberry Pi 3 with the real Uno and sensors.
> - **[SIM]**: measured on a PC (x86_64, Kali Linux under WSL2, gcc 14) with the simulated pump.
>   These test the logic and the method, not the Pi's timing or its SD card.
> - **TODO (Pi)**: not measured yet. Nothing is filled in until it has been measured.
>
> The 48-hour soak has not run yet, and the pump is still simulated.
>
> **Pending (not measured, nothing claimed):** the 48 h soak; the soak heartbeats and CPU/RSS over
> time (need the supervisor); sample-to-storage latency on the Pi; every fault injection on the
> real hardware (Uno unplugged, power pulled, pump cap, supervisor `kill -9` trials); diagnosis
> accuracy with real water; the store benchmark on the Pi's SD card. The only [Pi] numbers below
> are from the M3 pipeline runs on Oct 29.

The plan these measurements answer is `DESIGN.md` §6. The failure modes are in `DESIGN.md` §7.

## 1. Latency and timing

**Sample-to-storage latency (DESIGN §6 #1).** _TODO (Pi):_ the distribution (p50/p90/p99/max)
from the sampler's `CLOCK_MONOTONIC` stamp to the record being durable, idle and under
`stress-ng --cpu 4`. The record already carries the sampler's `mono_ns`. The durable time comes
from the store's sync stamps, or from an instrumented run.

**[Pi] M3 pipeline, 2026-10-29, commit 55b55db** (`docs/evidence/m3-demo-2026-10-29.txt`):
- 45 s run: sampler `sent=86 send_drops=0 bad_frames=0`, hub `received=86 rejected=0`.
- 6 syncs, `max_sync_us=6626`, so the slowest batched `fdatasync` on the SD card took 6.6 ms.
- An earlier 30 s run (commit c869ee3) had `bad_frames=4` of 78: garbled serial lines, discarded
  and counted.

**[SIM] Watering intent saved before the relay switches on** (`tests/it_engine.sh` scenario 1):
- The intent record's `mono_ns` comes before the simulated relay's ON time by 3.1–4.8 ms in three
  runs on Dec 4: 4023 µs and 3144 µs normal, 4816 µs under ASan/UBSan.
- This shows the order (save, then switch). It doesn't show `fdatasync` reaching the disk.

## 2. Resource footprint

_TODO (Pi):_ CPU % and RSS for each process at steady state and over the whole soak, plotted from
the soak log. No numbers yet: nothing has run on the Pi.

**Where each soak number comes from.** The supervisor appends to `DIR/plant.log` (one key=value
line per record; `src/supervisor/supervisor.c`): a `kind=status` line per process every minute,
and a line for each start, exit, HUNG kill and restart. Every line starts
`t=<wall time> mono_ms=<monotonic ms>`. Use `mono_ms` for intervals: `t` is only right once NTP
has set the clock (no RTC on the Pi 3). A child's heartbeat line is copied as is after `hb=`.

| Soak number | Field(s) in `plant.log` |
|---|---|
| Which code ran, with real timings | the `kind=start` line: `rev=` (the commit built), `test_timings=0` (a run with `1` used `-t` and doesn't count), `backend=sim` |
| RSS per process, and its trend over 48 h | `rss_kb` in `kind=status name=<process>` (pumpd, hub, sampler, supervisor) |
| CPU % per process | Δ`cpu_ms` / Δ`mono_ms` × 100 between two status lines with the **same pid** (a restart starts a new counter) |
| Total CPU % | the sum over the four processes |
| Restarts, and why | `kind=exit` (`how=exited:N` or `signal:N`, `hung=`), `kind=restart`; `restarts=` in status lines |
| Hangs | `kind=hung` lines; `silent_ms`, and the process's last heartbeat after `hb=` |
| Time to the hub's first heartbeat (replaces the UNMEASURED `CFG_HEARTBEAT_STARTUP_MS`) | not measured by `plant.log` (status lines are a minute apart): time it on the Pi with the steps in the soak runbook |
| Storage (mechanism D) | hub `hb=`: `records`, `syncs`, `max_sync_us` |
| Sensor link | sampler `hb=`: `frames_ok`, `bad_frames`, `send_drops`, `since_valid_ms` |
| Pump control (SIMULATED) | pumpd `hb=`: `state`, `hub`, `runs`, `rejected`, `drops`, `drops_while_on` |
| Supervisor downtime | a gap in `mono_ms` between status rounds, or a second `kind=start` line |

Targets (DESIGN §6 #7): flat RSS (no growth trend) and total CPU < 10 % on the Pi 3.

**[SIM]** For scale only: an idle `hub` with no sampler held `VmRSS` at 1408 kB, sampled at 0, 10,
20 and 30 s (Dec 4). No growth shows over 30 s. A real check needs 48 h.

## 3. Domain metric: diagnosis accuracy

_TODO (Pi):_ at least 5 provoked episodes of each case (dry pot and water, tube pulled from the
pot, inlet lifted from the tank, probe pulled from the soil), labelled by hand and compared with
the engine's `DIAG`. This needs the pump. Until then the verification logic has only been tested
on synthetic inputs (`tests/test_verify.c`), which is not an accuracy measurement.

## 4. Fault injection

| Failure (DESIGN §7) | Injected | What the system did | Evidence | Kind |
|---|---|---|---|---|
| Torn write after power loss | 13 garbage bytes appended to `plant.plog` by hand (not a power cut) | Hub cut the tail at startup and logged `RECOVERED dropped=13B` | `m3-live-run-2026-10-29.txt` | **[Pi]** |
| Hub crash mid-watering | `kill -9` of the hub during a dose | Relay stays ON until the next hub, which switches it OFF first, then locks out `UNFINISHED_WATERING` | `it_engine.sh` #3 | [SIM] |
| Hub hangs mid-watering | `SIGSTOP` of the hub with `pumpd` running the pump | `pumpd` switched OFF by itself after 5021 ms ON (`HUB_SILENT`, cutoff 5 s) | `it_pumpd.sh` #4 | [SIM] |
| Hub killed mid-watering | hub killed ~500 ms into a dose under `pumpd` | relay ON 503 ms in total | `it_pumpd.sh` #5 | [SIM] |
| Pump process killed | `kill -9` of `pumpd` mid-dose | relay stays latched; the next `pumpd` switches it OFF before listening | `it_pumpd.sh` #7 | [SIM] |
| Probe out of soil | a single soil reading of exactly 0 | `BLOCKS 0x39` logged right after the 0 (watering blocked); cleared by the 5th good reading | `it_engine.sh` #4 | [SIM] |
| Garbage / unauthorized ACKs | 8 malformed ACKs, 5 bad datagrams; an ACK from another uid | rejected and counted, nothing logged, lockout kept | `it_plantctl_ack.sh` #5, #15 (PR #10) | [SIM] |
| ACK whose `fdatasync` failed | ACK bytes in the log without `ACK_SAVED`, then restart | still locked out | `test_water_ack.c` (PR #9) | [SIM] |
| Sensor unplugged 10 min | _TODO (Pi):_ unplug the Uno's USB during the soak | | | |
| Pump cap | _TODO (Pi):_ cap lowered for the test, 10 trials (DESIGN §6 #3b) | | | |
| Power pulled mid-write | _TODO (Pi):_ 20 trials (DESIGN §6 #2) | | | |

## 5. Mechanism comparisons

### D: batched sync vs. sync on every record

**[SIM]** Measured Dec 4 with `tests/bench_store.c`. Times are per append in µs, including the
sync when one happens. 2000 sample records per run, back to back, 3 runs per row (the table gives
the range over the 3 runs).

- **Environment:** Kali Linux under WSL2, kernel `6.6.87.2-microsoft-standard-WSL2`, 12 logical
  CPUs, gcc 14.3.0, `-O2`. The log is on WSL's ext4 root, which is a virtual disk file on the
  Windows host's SSD. This is a PC, not the Pi's SD card.
- **Method:** each run opens a fresh log in a new directory and appends with the real
  `store_append`. `durable` passes `STORE_DURABLE` on every record (write + `fdatasync`, the way
  watering intents are saved). `batch` passes no flag, so the store's own policy applies.
- **Load:** "loaded" rows ran with 12 shell busy loops (one per CPU) started before and killed
  after the runs. No other load control.
- **Reproduce:**
  ```sh
  make eval
  for m in durable batch; do for i in 1 2 3; do
    build/bin/bench_store /tmp/bench-$m-$i 2000 $m; done; done
  # loaded: start the busy loops, rerun with new directory names, then stop them
  for c in $(seq "$(nproc)"); do (while :; do :; done) & done
  for m in durable batch; do for i in 1 2 3; do
    build/bin/bench_store /tmp/bench-L$m-$i 2000 $m; done; done
  kill $(jobs -p)
  ```

| Policy | CPU | p50 | p90 | p99 | max | syncs | wall |
|---|---|---|---|---|---|---|---|
| durable (write + `fdatasync` every record) | idle | 1033–1075 | 1541–1564 | 2009–2057 | 2601–23333 | 2001 | 2.4 s |
| batch (store policy: 50 records or 10 s) | idle | 0 | 0–1 | 1022–1089 | 1603–2058 | 41 | 0.05 s |
| durable | loaded | 3025–3969 | 6701–7592 | 11079–32006 | 88016–97605 | 2001 | 7.6–9.0 s |
| batch | loaded | 1 | 1 | 2578–3927 | 7978–10499 | 41 | 0.13–0.17 s |

Takeaway from the PC: batching costs nothing for most appends and puts the sync cost on 1 append
in 50. A sync on every record is about 1 ms per sample idle and several ms loaded, with tails near
100 ms. That's why only the records whose loss could cause harm (intent, diagnosis, lockout, ACK,
ACK_SAVED) are durable. An earlier run on the same machine had an idle durable p99 of 71 ms, so
these numbers are noisy. _TODO (Pi):_ the same runs on the Pi's SD card. That's the comparison
that counts, and the SD card could look very different.

### E: process isolation

**[SIM]** From the fault table: with pump control inside the hub, a hub crash left the relay ON
until the next start (`it_engine` #3). With pump control in `pumpd`, a hung hub was cut off after
about 5 s, and a killed hub after about 0.5 s (`it_pumpd` #4, #5). With the hub using pumpd (PR B),
on the Pi: a hub frozen 3 s into the production 20 s dose had the relay OFF 4957 ms later, while it
was still frozen (before: ON until the hub was resumed); a killed hub, OFF at once (`it_engine` #3).
_TODO (Pi):_ supervisor restart times for each child, 20 `kill -9` trials (DESIGN §6 #3), once the
supervisor exists.

## 6. Limitations

- **Pump simulated.** No real water has been moved, so the diagnosis results and the pump timing
  are untested on hardware.
- **Placeholders.** Every `CFG_ENG_*` threshold marked `UNMEASURED` (soil bands, tank distances,
  dose, verify window, noise) is a guess until calibrated on the real pot and tank.
- **Uno as ADC; resistive probe** (DESIGN §5). The probe reads 0 in air, so a pulled probe looks
  like very dry soil. We block on an exact 0, which may also block genuinely dry soil. A floating
  A0 read 409–446, which looks like wet soil, so a loose wire probably isn't detected.
- **pumpd killed or hung: relay latched (outstanding, hardware).** The hub uses pumpd, but if pumpd
  itself dies or hangs nothing in software can switch the relay OFF. The supervisor restarts it, and
  the relay must go OFF when its GPIO is not driven. Until that is verified on the bench, the system is
  not safe for unattended physical operation.
- **Durability depends on the SD card.** If the card reports a flush it didn't do, power loss can
  lose records we think are safe. Our ACK design fails toward "still locked out" in that case.
- **One log file, replayed at every start.** Fine for weeks; a long-running device needs segments.
- **PC numbers aren't Pi numbers.** All the [SIM] timing comes from x86_64 WSL2.
