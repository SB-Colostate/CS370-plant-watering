# EVALUATION.md — Fault Aware Self Watering Plant System

> **Final (2026-12-10).** Three kinds of results are kept apart, and each one is labelled:
> - **[Pi]**: measured on the Raspberry Pi 3 with the real Uno and sensors.
> - **[SIM]**: measured on a PC (x86_64, Kali Linux under WSL2, gcc 14) with the simulated pump.
>   These test the logic and the method, not the Pi's timing or its SD card.
> - **Not measured**: listed as such. Nothing is filled in unless it was measured.
>
> **The soak ran on the Pi for 74 h 59 min** (2026-12-07 15:43 to 2026-12-10 18:42 MST, commit
> `9cc2c20`, real Uno and sensors, pump SIMULATED via `pumpd --sim`). Evidence:
> `docs/evidence/soak-2026-12-10/` (`plant.log`, `summary.txt`, `soak-T0.txt`, `soak-notes.txt`).
>
> **Full fault trial on the Pi** right before the soak (Dec 7, same commit `9cc2c20`, real Uno,
> `tools/soak.sh practice`): `kill -9` of the sampler, Uno USB unplugged and replugged (twice
> each), then a reboot with the service coming back by itself. Every step passed (8 PASS,
> 0 FAIL) and the system recovered on its own each time (§4). Evidence: `practice-plant.log`,
> `practice-plantctl-tail.txt` in the same folder.
>
> **Not measured (nothing claimed):** diagnosis accuracy with real water and pump-cap trials on
> hardware (both need the real pump); power-pull trials; a sample-to-storage latency distribution
> on the Pi.

The plan these measurements answer is `DESIGN.md` §6. The failure modes are in `DESIGN.md` §7.

## 1. Latency and timing

**Sample-to-storage latency (DESIGN §6 #1). Not measured as a distribution.** The record carries
the sampler's `mono_ns`, but we did not build the instrumented run that stamps the durable time per
record. What we have instead is the batched-sync behaviour over the whole soak (below) and the
store benchmark (§5 D).

**[Pi] Soak timing, 75 h idle (`plant.log`, hub and sampler heartbeats):**
- Throughput: 510,379 records at 1.89 records/s (soil + level every ~1.06 s), 25,519 batched
  `fdatasync` calls (0.095/s, about one per 20 records), `received=510372 rejected=0`.
- Slowest batched sync, as it rose over the run (`max_sync_us` is a running maximum):

| Time (MST) | Syncs so far | `max_sync_us` |
|---|---|---|
| Dec 7 15:44 (T0+1 min) | 6 | 6,635 |
| Dec 7 16:19 | 205 | 18,780 |
| Dec 7 17:37 | 647 | 22,676 |
| Dec 8 00:37 | 3,029 | 51,752 |
| Dec 9 15:39 (T0+47.9 h) | 16,313 | **975,974** |

  One sync took about 1 s, once, in 25,519. That is the SD card, not the CPU (load average 0.08).
  Batching kept it off the sample path: the sampler never went more than 1,059 ms without a valid
  frame and dropped nothing (`send_drops=0`).
- Heartbeats: every child's `hb_age_ms` stayed ≤ 1,002 ms (median ~500 ms) in all 4,499 status
  rounds, against the 5 s watchdog. Status rounds came every 60.000 ± 0.006 s, so the supervisor's
  poll loop never stalled.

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

**[Pi] Soak, 75 h, one pid per process for the whole run (no restarts).** CPU % is
Δ`cpu_ms`/Δ`mono_ms` over the whole run; "hourly" is the range over 74 one-hour windows. RSS is
`VmRSS` sampled every minute (4,499 samples per process).

| Process | RSS first → last (kB) | RSS range | CPU % overall | CPU % hourly (min / median / max) | CPU time total |
|---|---|---|---|---|---|
| hub | 1,456 → 1,456 | flat | 0.070 | 0.067 / 0.070 / 0.071 | 187.8 s |
| pumpd (`--sim`) | 1,432 → 1,432 | flat | 0.061 | 0.057 / 0.061 / 0.064 | 163.8 s |
| sampler | 1,416 → 1,416 | flat | 0.056 | 0.054 / 0.056 / 0.057 | 151.7 s |
| supervisor | 1,536 → 1,536 | flat | 0.044 | 0.042 / 0.044 / 0.046 | 119.9 s |
| plantweb | 1,604 → 1,628 | +24 kB | 0.034 | 0.022 / 0.029 / 0.064 | 90.6 s |
| **Total** | **7,468** | | **0.27** | | |

![RSS and CPU per process over the 75 h soak](docs/evidence/soak-rss-cpu.png)

*Plotted from `plant.log` (every status line for RSS; CPU per one-hour window). Dashed line: 48 h.*

Against the targets (DESIGN §6 #7): total CPU 0.27 % (target < 10 %) and no RSS growth in four of
five processes. plantweb grew 24 kB in two small steps (hours 0 and 33) and then stayed flat; it served 15,645 pages over the run
(`dropped=537` connections closed before a full request, `not_found=39`). The system was idle the
whole soak (no watering, pump simulated), so these are idle numbers; a loaded-CPU soak was not run.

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

## 3. Domain metric

**[Pi] Sustained sample rate with drop accounting, over the soak.** For an unattended plant
waterer, the question is whether the device always has a fresh soil and reservoir reading to decide
on. Every record carries a sequence number, so drops are counted, not guessed: the sampler sent
510,372 readings, the hub received 510,372 and stored 510,379 records (the 7 extra are system
events), 0 rejected, at a sustained 1.89 records/s. Over 75 h: 255,186 Uno frames parsed, **0 bad frames**, 0 dropped sends, and the
longest time without a valid frame was **1,059 ms** (the Uno sends about once per second). The
engine stayed `IDLE` with `blocks 0x00` the whole run: the probe never read 0 and the tank level
stayed at 5.2 cm (`plantctl-status.txt`).

**Diagnosis accuracy: not measured.** The plan was at least 5 provoked episodes of each case (dry pot and water, tube pulled from the
pot, inlet lifted from the tank, probe pulled from the soil), labelled by hand and compared with
the engine's `DIAG`. This needs the pump. Until then the verification logic has only been tested
on synthetic inputs (`tests/test_verify.c`), which is not an accuracy measurement. The real pump
was never connected, by team decision, so this stays unmeasured.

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
| 75 h unattended run | none (soak) | 0 exits, 0 hangs, 0 restarts until the planned stop; every child exited 0 on SIGTERM | `plant.log` last 4 lines, `summary.txt` | **[Pi]** |
| Sampler killed | `kill -9` of the sampler, 2 practice runs | supervisor logged `how=signal:9` and restarted it **999 ms and 1,000 ms** later (the 1 s first backoff); hub logged `SAMPLER_RESTART`; pump stayed OFF | `practice-plant.log` 15:19:10, 15:30:17 | **[Pi]** |
| Uno USB unplugged | cable pulled ~2 min, 2 practice runs | sampler exited 3 (0.52 s after the last frame); hub set `BLOCKS 0x03` (`SOIL_STALE`, `LEVEL_STALE`) exactly **4.500 s** after the last sample (`CFG_ENG_STALE_MS`); sampler retried with backoff 2→4→8→16→32→60 s; no watering possible while blocked | `practice-plant.log`, `practice-plantctl-tail.txt` seq 540–547 | **[Pi]** |
| Uno replugged | cable back in | next restart (#7) read frames at once; blocks cleared to `0x00` within **2 ms** of `SAMPLER_RESTART`. Recovery time is bounded by the backoff in force (up to 60 s) | `practice-plantctl-tail.txt` seq 548–562 | **[Pi]** |
| Pi rebooted | `sudo reboot` after practice | systemd user unit came back by itself 35.6 s after boot (`kind=start mono_ms=35630`), warm-up cleared 30 s later | `practice-plant.log` 15:38:12 | **[Pi]** |
| Sensor unplugged *during* the soak | **missed.** The unplug was scheduled for T0+20h (`soak-T0.txt`) but not carried out, so the soak log itself has no injected fault (`since_valid_ms` never above 1,059). The same fault on the same build and hardware is in the pre-soak trial above | — | `soak-T0.txt`, `plant.log` | — |
| Pump cap | **not performed** on hardware | — | — | — |
| Power pulled mid-write | **not performed** (only the hand-made torn tail above) | — | — | — |

**Log excerpt, clean stop at the end of the soak** (`plant.log`, [Pi]):
```
t=2026-12-10T18:42:27.752 ... kind=status name=hub pid=2038 running=1 up_s=269939 restarts=0 rss_kb=1456 cpu_ms=187830 hb_age_ms=505 hb=hub pid=2038 received=510372 rejected=0 records=510379 syncs=25519 max_sync_us=975974 phase=IDLE
t=2026-12-10T18:42:43.056 ... kind=exit name=sampler pid=2039 up_s=269955 how=exited:0 hung=0 then=stopping
t=2026-12-10T18:42:43.056 ... kind=exit name=plantweb pid=2040 up_s=269955 how=exited:0 hung=0 then=stopping
t=2026-12-10T18:42:43.061 ... kind=exit name=pumpd pid=2037 up_s=269955 how=exited:0 hung=0 then=stopping
t=2026-12-10T18:42:43.066 ... kind=exit name=hub pid=2038 up_s=269955 how=exited:0 hung=0 then=stopping
```
The stop order (sampler and plantweb first, pumpd, then the hub) is the reverse of the start order.

**Log excerpt, Uno unplug and replug in practice** ([Pi], `plantctl tail` on the practice log):
```
 546  2026-12-07 15:30:36  94638.752  level   5.6 cm          <- last frame before the unplug
 547  2026-12-07 15:30:41  94643.252  system  BLOCKS 0x03     <- SOIL_STALE|LEVEL_STALE, +4.500 s
 548  2026-12-07 15:32:39  94761.307  system  SAMPLER_RESTART pid=345138   <- after replug
 562  2026-12-07 15:32:39  94761.309  system  BLOCKS 0x00     <- watering allowed again
```
and from `practice-plant.log`:
```
t=2026-12-07T15:30:17.685 kind=exit name=sampler pid=344851 up_s=75 how=signal:9 hung=0 then=restart_in_ms:1000
t=2026-12-07T15:30:18.685 kind=restart name=sampler pid=344909 restart=1
t=2026-12-07T15:30:37.461 kind=exit name=sampler pid=344909 up_s=18 how=exited:3 hung=0 then=restart_in_ms:2000
t=2026-12-07T15:31:39.491 kind=exit name=sampler pid=344951 up_s=0 how=exited:3 hung=0 then=restart_in_ms:60000
t=2026-12-07T15:32:39.492 kind=restart name=sampler pid=345138 restart=7
```
The simulated pump logged only `OFF` through all of this (`pump.sim.log`).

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
these numbers are noisy. The Pi soak backs the choice: with batching, one ~1 s SD-card sync in 25,519 never delayed
sampling (§1). A per-record sync on that card would have put that stall on a sample.

### E: process isolation

**[SIM]** From the fault table: with pump control inside the hub, a hub crash left the relay ON
until the next start (`it_engine` #3). With pump control in `pumpd`, a hung hub was cut off after
about 5 s, and a killed hub after about 0.5 s (`it_pumpd` #4, #5). With the hub using pumpd (PR B),
on the Pi: a hub frozen 3 s into the production 20 s dose had the relay OFF 4957 ms later, while it
was still frozen (before: ON until the hub was resumed); a killed hub, OFF at once (`it_engine` #3).
**[Pi]** Supervisor restart time after `kill -9` of the sampler: 999 ms and 1,000 ms in two
practice trials, i.e. the configured first backoff (1 s) plus about 1 ms. The planned 20 trials per
child (DESIGN §6 #3) were not run. The restart path is also covered by `it_supervisor` [SIM] (kill -9 → `kind=exit` + `kind=restart`; SIGSTOP →
`kind=hung` with the last heartbeat), but the soak itself had no restarts to time.

## 6. Limitations

- **No injected fault inside the 48 h window.** The course requires one during the soak; ours was
  scheduled at T0+20h and missed. The unplug and `kill -9` behaviour on this exact build is shown by
  the pre-soak trial instead, which is weaker evidence than a fault inside the soak log.
- **Fault trial size on the Pi.** The pre-soak trial ran each fault twice (sampler `kill -9`, Uno
  unplug/replug) plus a reboot, all passing, alongside the M3 torn-tail recovery. Power pulls, the
  pump cap and kills of the hub/pumpd are covered by the [SIM] integration tests; repeating each
  fault 20 times on the Pi would give a timing distribution rather than two data points.
- **Idle soak only.** Nothing watered and no CPU load was applied during the soak, so CPU/RSS are
  idle figures. Loaded-CPU timing exists only from the PC benchmark.
- **No per-record latency distribution on the Pi.** We report the running maximum sync time, not
  p50/p90/p99 from the device.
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
