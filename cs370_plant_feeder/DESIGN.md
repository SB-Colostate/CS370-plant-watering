# DESIGN.md — Fault Aware Self Watering Plant System

**Team:** Samuel Berman · Jim Guadagnoli
**Milestone:** M2 design document, updated for the final submission · **Version:** 0.2 (2026-12-04); §11 lists what M2 got wrong
**Repo:** SB-Colostate/CS370-plant-watering · **Builds on:** `PROBLEM.md` (M1). §10 lists what changed since the memo.

> Items marked **[TEAM]** are open decisions we still have to agree on before submitting.

---

## 0. Summary

The users are us (see `PROBLEM.md`): Sam, with potted plants at home in Florida and frequent travel, and Jim, with potted plants in Fort Collins and stretches away from home. A timer waters whether or not the plant needs it, and it can't tell when it has failed. Our device waters **only when the soil needs it**, then **verifies every watering with both sensors**: a **soil probe** (did the soil get wetter?) and an **ultrasonic reservoir gauge** (did water actually leave the tank?). Level dropped but soil stayed dry means a leak. The pump ran but the level didn't drop means the pump or line failed. An empty tank means the pump never runs dry. No single threshold can make these calls; they take both sensors, compared over time.

---

## 1. Architecture

![System architecture](docs/architecture.png)

*Figure 1: processes, kernel components, and data rates. Editable source: FigJam board "CS370 Plant Watering - System Architecture".*


**Rates on every arrow**

| Path | Rate | Notes |
|---|---|---|
| Soil → Uno → `/dev/ttyACM0` | 1 frame/s (~12 B) | Uno averages 8 ADC reads |
| HC-SR04 → `level_sampler` | 1 sample/s (5 pings) | median of 5 |
| samplers → hub (Unix socket) | 1 msg/s each | struct with seq + monotonic timestamp |
| hub → storage | ~2 records/s, fsync every 10 s or 50 records | see §4 |
| hub → pump relay | event-driven; ≤ 1 watering/hour; **hard cap 10 min per run** | see §3 |
| supervisor heartbeat → log | 1/min (soak spec requires ≥ 1/hr) | liveness, RSS, counts |

**Wiring for M3 (as built):** both sensors stay on the Uno, which sends one line per ~1.1 s, `SOIL,<0-1023>,DIST,<cm>`, over `/dev/ttyACM0`. One `sampler` process reads it and sends one datagram per reading to the hub. Moving the HC-SR04 to Pi GPIO23/24 (1 kΩ/2 kΩ echo divider, its own sampler) is deferred past M3. If it moves, the second sampler plugs into the same socket and message format.

---

## 2. Mechanism mapping

We implement **D** and **E** from the Section 3.2 menu. A stretch goal is **C**.

### D — Custom storage layer: crash-consistent append-only log
- **Component:** `src/store/`. Fixed-size 32-byte binary records `{magic, sensor_id, flags, seq, mono_ns, wall_s, value, crc32}` (layout in `src/store/record.h`) appended to one log file, `plant.plog`. Record *i* has seq *i*. M3 uses a single file, not daily segments: the Pi 3 has no RTC, so wall-clock dates can't name or order files. Segment rolling by seq is post-M3.
- **Why the user needs it:** after a power blip on an unattended SD card, the system must still know **when it last watered**. Otherwise it may water twice, and overwatering kills plants faster than drought. Decisions also depend on history (drying rate, the last result).
- **Crash story:** on startup, the first record with a bad magic, a bad CRC, or a seq that isn't its index marks a torn write. The log is truncated there and a durable `RECOVERED` event records the bytes dropped. A watering **intent** record is fsynced *before* the relay switches on; an intent with no completion record forces a lockout instead of a second watering.
- **Measured by:** batching vs. fsync cost; recovery after power pulls mid-write (§6).

### E — Multi-process architecture with a supervisor
- **Component:** `src/supervisor/` (M5: start/stop/logging, restarts with backoff, and start order: pumpd, then the hub once `pumpd.sock` is listening, then the sampler once `hub.sock` is bound, read from `/proc/net/unix`, then `plantweb`; only the first start is ordered; heartbeat watchdog: a child silent for 5 s, or with no first heartbeat within 30 s, is SIGKILLed and restarted; soak log `DIR/plant.log`: a status line per process every minute, plus start/exit/HUNG/restart lines), `src/sampler/` (one process for both Uno sensors at M3), `src/hub/`, and `src/web/` (`plantweb`, M5: a read-only status page on the LAN, port 8370, that reads the log and `plant.log` and never writes or talks to the hub or pumpd; supervised like the others; `docs/plantweb.md`). The sampler sends data to the hub over a Unix domain datagram socket (`struct plant_msg` in `src/common/msg.h`).
- **Why the user needs it:** the likely failures are hardware: the USB-serial link resets, a probe gets knocked out, a jumper works loose. A hung serial read must not freeze the pump logic. One process per sensor means a dead sensor costs only its own data: the hub marks it STALE and **stops watering** instead of guessing. Restarts back off exponentially (1 s → 60 s) so an unplugged sensor can't cause a restart storm.
- **Measured by:** `kill -9` and unplug trials: detection latency, recovery time, samples lost (§6).

*Stretch:* **C** (`SCHED_FIFO` for ultrasonic echo timing, compared against the default scheduler under load) only if measurements show the median filter doesn't already absorb the jitter.

---

## 3. Analysis engine (our own logic, no models)

The hub runs a **watering state machine**:

`IDLE → NEEDS_WATER → WATERING → VERIFYING → IDLE`, with `FAULT_*` and `LOCKOUT` side states.

- **Needs water:** smoothed soil (EWMA) in the dry band for ≥ N minutes, with hysteresis.
- **Pre-check:** reservoir above minimum, or `FAULT_RESERVOIR_EMPTY` (the pump never runs dry).
- **Watering:** fixed dose, recording level before and after. The pump also stops early if the reservoir hits its minimum mid-run.
- **Hard 10-minute pump cap (safety):** no single run may exceed **10 min**, whatever the state machine asks for. It's enforced twice: (1) the hub arms a `timerfd` deadline when the relay goes ON and forces it OFF at expiry; (2) the **supervisor** independently tracks the pump-on time from the hub's intent message and, if the deadline passes, kills the hub and drives the relay OFF itself. A hung or crashed hub therefore can't leave the pump running. Hitting the cap logs `FAULT_PUMP_TIMEOUT` and enters lockout.
- **Verification (the fusion step):**

| Reservoir level change | Soil change within T minutes | Diagnosis |
|---|---|---|
| dropped ≈ expected | rose | ✅ normal watering |
| no change | no change | `FAULT_PUMP` (dead pump, relay, or clogged line) |
| dropped | no change | `FAULT_LEAK` (tube off, water went elsewhere) or probe out of soil |
| no change | rose | `FAULT_SENSOR_LEVEL` (gauge not tracking) |
| dropped | rose, then falls unusually fast | `CHANNELING` (water runs down the pot wall in dry, hydrophobic mix): log it and switch to smaller split doses |

Outside the verification window, carried over from the M1 memo: soil that **stays wet** for a long time suppresses watering (overwatering / root-rot risk), and a soil reading **flat-lined or pinned at a rail** is a sensor fault, so the system fails safe with the pump OFF.

- **Lockout:** ≤ 1 watering/hour and a daily volume cap, so one bad sensor can't empty the tank onto the floor.
- **Drying rate:** slope between waterings, used to predict the next watering and flag sudden changes.

Thresholds are tuned on episodes we **provoke on purpose**: dry pot, tube pulled from the pot, inlet lifted from the tank, probe pulled from the soil.

---

## 4. Storage and data

| What | Rate | Format | Retention |
|---|---|---|---|
| Soil samples | 1/s | 32-byte binary record | 30 days of raw data, then hourly rollups (min/mean/max) kept for the project |
| Level samples | 1/s | 32-byte binary record | same |
| Watering events (intent / complete / diagnosis) | ≤ 24/day | same record type, `flags` = event | kept forever (tiny) |
| Supervisor heartbeat | 1/min | text line in `plant.log` | rotated at 10 MB, 5 files |

- **Volume:** 2 rec/s × 32 B × 86,400 s ≈ **5.5 MB/day**, ~170 MB per 30 days.
- **Write policy:** `fsync()` every **10 s or 50 records**; watering intents are fsynced **immediately**. Batching limits SD wear; the per-event fsync protects the one record whose loss could cause harm.
- **Power dies mid-write:** we lose ≤ 10 s of samples (soil changes over hours). Torn tails fail the CRC check and are truncated; an unfinished watering forces a lockout.

---

## 5. Constraints and substitutions

| Ideal | What we're using | What the gap costs us |
|---|---|---|
| Pi 5 (memo) | **Pi 3** | Budget. Slower builds; ample headroom for 2 Hz sensors. |
| ADS1115 / MCP3008 ADC (memo) | **Uno as USB ADC** until an ADC is ordered | Extra device and a serial link that can fail on its own, which we treat as a real failure mode the supervisor must handle. |
| Capacitive soil probe (memo) | **Kit resistive probe** | It corrodes, so it's powered only during reads. Raw ADC counts, not % moisture: we calibrate dry/wet per pot and claim no more. |
| HALJIA float switch (memo) | **HC-SR04** | It's a *gain*, not a downgrade: a level reading instead of one bit (see §10). Cost: needs an echo divider and is noisy < 2 cm, so we use median-of-5 and a tank deep enough to stay in range. |
| Pump installed | **Pump on order** | Until it arrives, the pump is **simulated** (GPIO LED + water moved by hand), labeled as simulated everywhere. |
| Camera, temp/humidity | **Deferred** | Added after the two-sensor pipeline and soak are solid; not graded mechanisms. |
| Months of real cycles | **Provoked episodes + replay** | Ground truth comes from pots we dry and water on purpose; replayed data is labeled as such. |

---

## 6. Evaluation plan

| # | Measurement | Method | Target |
|---|---|---|---|
| 1 | Sample-to-storage latency | Timestamp at sampler (CLOCK_MONOTONIC) vs. at durable write; idle vs. `stress-ng --cpu 4` | p99 < 15 s (bounded by fsync batching); watering intent fsync p99 < 100 ms |
| 2 | Recovery after power cut mid-write | Pull power during writes, 20 trials; run recovery; compare against expected seq | 0 corrupt records accepted; ≤ 10 s of data lost; 0 double-waterings |
| 3 | Child crash recovery (E) | `kill -9` each child, 20 trials each, random times | Detection < 2 s; restart < 5 s; hub stays up 100 % of trials |
| 3b | Pump cap enforcement | `SIGSTOP` the hub mid-watering (cap lowered to 30 s for testing), 10 trials | Relay OFF within cap + 1 s in 10/10 trials |
| 4 | Sensor unplug (E, demo scenario) | Unplug Uno USB / HC-SR04 for 10 min | Fault logged < 5 s; no watering while blind; auto-recovery after replug |
| 5 | Ultrasonic accuracy & jitter | 50 samples at 5 known distances (ruler); stretch: SCHED_FIFO vs. default under load | ±1 cm after median filter |
| 6 | Diagnosis accuracy (domain metric) | ≥ 5 provoked episodes of each case in §3 | Correct diagnosis ≥ 90 %; 0 dry pump runs |
| 7 | Resource footprint | RSS + CPU per process from heartbeats over the 48 h soak | Flat RSS (no growth trend); total CPU < 10 % on the Pi 3 |

---

## 7. Failure-mode table

| Component | Failure | Detection | Response | Log shows |
|---|---|---|---|---|
| Soil probe / Uno | USB unplugged, Uno reset | `read()` error/EOF or no frame for 5 s | sampler exits; supervisor restarts with backoff; hub marks soil STALE → **no watering** | `WARN soil STALE since …`, `INFO soil_sampler restart #n` |
| Soil probe | Probe pulled from soil (reads exactly 0) | any raw reading of exactly 0 (M3: the probe read 0 in air) | engine block `SOIL_RAIL` at once: **no watering**, and a watering in progress is stopped; clears after 5 good readings in a row, then the dry dwell, limits and lockouts apply as usual | `BLOCKS` with bit `0x08` |
| Soil probe | Flat-lined or shorted (disconnected, corroded, or wet electronics) | pinned at 1023, or no change across a watering that drew water from the tank | `FAULT_SENSOR_SOIL`; pump OFF | `FAULT soil_flatline value=…` |
| Serial frames | Garbled line | parse/format check fails | discard line, count it | `bad_frames=n` in heartbeat |
| HC-SR04 | Unplugged / no echo | pulse timeout on all 5 pings | level STALE → watering blocked | `WARN level no_echo` |
| HC-SR04 | Noisy reading | spread of 5 pings > threshold | discard sample | `level_rejects=n` |
| Reservoir | Empty / below min | level reading | `FAULT_RESERVOIR_EMPTY`; pump never runs | `FAULT reservoir_low level=…cm` |
| Pump / tubing | Dead pump, clog | level unchanged after dose | `FAULT_PUMP`; lockout | `FAULT pump_no_flow` |
| Pump / tubing | Leak, tube off pot | level dropped, soil unchanged | `FAULT_LEAK`; lockout | `FAULT leak_suspected` |
| Any child process | Crash / hang | `waitpid` / missed heartbeat on socket | restart with backoff (1 s → 60 s) | `ERROR child=… exit=… restarting in …` |
| Hub | Crash | supervisor `waitpid` | restart; storage recovery runs; pump relay forced OFF at start | `ERROR hub died`, `INFO recovery truncated n bytes` |
| Pump | Stuck ON (hub hung, logic bug) | 10-min deadline: hub `timerfd`, backed by supervisor | relay forced OFF; hub killed if unresponsive; lockout | `FAULT pump_timeout ran=600s → relay OFF` |
| Storage | Torn write after power loss | CRC/magic mismatch on startup scan | truncate to last valid record | `INFO recovered seq=… dropped=…` |
| Storage | Disk filling | free space check each hour | rotate/rollup old segments; refuse new raw data below 5 % free | `WARN disk_free=…%` |
| Whole Pi | Power loss mid-watering | intent record without completion | lockout until a human acknowledges | `WARN unfinished watering found → LOCKOUT` |

**An exact 0 from the soil probe is untrusted (M4).** In M3 the probe read exactly 0 in air, so a probe out of the soil can't be told from very dry soil. This is a conservative policy pending calibration in the real pot: if dry soil also reads 0, the system won't water it and shows the block instead. It does not prove that every disconnection is detected: a floating A0 (nothing connected, M2) drifted at 409–446, which looks like wet soil, so a loose signal wire would likely stop watering without being flagged (not measured).

---

## 8. Ownership map

Final split. Jim, who had the hardware in person, took the parts that touch it directly; Sam, working remotely, took the watering engine and pump control, which could be built and tested in simulation. Each partner reviewed the other's PRs.

| Area | Written by (M3) | Status | Notes |
|---|---|---|---|
| Hardware, wiring, Uno firmware (`arduino/`) | Jim | done (M2) | in-person; owns all physical integration |
| Sampler: `src/sampler` (both Uno sensors) | Jim (with Claude Code) | M3 | serial tty |
| Storage layer (mechanism D): `src/store` | Jim (with Claude Code); Sam reviews | M3 | |
| Hub: `src/hub` (receive + store) | Jim (with Claude Code); Sam reviews | M3 | engine hookup in `water.c` by Sam |
| Watering engine: `src/analysis` (filters, decisions, verification, lockouts) and `src/hub/water.c` | Sam; Jim reviews | M4–M5 | the fault-aware core: blocks, dry dwell, two-sensor verification, restart replay |
| Pump control: `src/pumpd`, `src/actuator` | Sam; Jim reviews | M5 | 10-min cap, hub-silence cutoff, relay OFF before listening |
| `plantctl status` / `ack`, stale detection | Sam; Jim reviews | M5 | lockout acknowledgment (PRs #9/#10) |
| Store benchmark (`tests/bench_store.c`), EVALUATION draft, README/DESIGN docs | Sam | M5 | basis of EVALUATION §5 |
| CLI `plantctl` | Jim (with Claude Code) | M3 | read-only |
| Supervisor (mechanism E): `src/supervisor` | Jim (with Claude Code) | M5: start/stop, logging, restarts, start order | restarts with backoff (1 s → 60 s, reset after stable uptime); first start in order pumpd → hub → sampler → plantweb, each of the first three waiting for the socket before it (bounded wait logged, never skipped); heartbeat watchdog (5 s, 30 s before the first heartbeat; hung child SIGKILLed and restarted); soak log `plant.log` (status per process every minute, start/exit/HUNG/restart lines). SIMULATED only (pumpd's `--sim` relay) |
| Status page `plantweb`: `src/web` | Jim (with Claude Code) | M5 | read-only LAN page (port 8370), supervised, started last. Reads the log incrementally and rebuilds the engine state with the rules of `plantctl status`'s `engine_status`, copied into `src/web/webstate.c`: **Sam to review**, and to decide whether both should share one helper |
| Soak tooling (`tools/soak.sh`, `docs/soak.md`) and evaluation | Jim (with Claude Code); docs: Sam (`sam/docs-*`) | M5 | 75 h soak run on the Pi Dec 7–10 |

The non-owner reviews every diff.

---

## 9. AI-use plan

- **Claude Code is for:** planning (plan mode first), explaining termios/libgpiod/fsync semantics, test fixtures and the replay harness, adversarial diff review, and debugging from **pasted evidence**.
- **Not for:** anything at runtime. The product makes **no network calls**: no LLM APIs, cloud, or pretrained models. Diagnosis logic in `src/hub/` is ours.
- **Visible boundary:** `make check-boundary` greps `src/` for network clients; Python lives only in `tools/` (the bring-up script `plantpi.py` moves there from `pi/`).
- **Hardware rule:** the agent can't see the breadboard (it already misread a floating pin as data; see PROMPTLOG.md), so no hardware conclusion without a measurement.

---

## 10. Changes since the M1 problem memo

The problem, the users, and the mechanisms (**E** and **D**) are unchanged. The hardware changed once we got it on the bench:

| M1 memo said | M2 design | Why |
|---|---|---|
| HALJIA float switch in the reservoir | **HC-SR04 ultrasonic level gauge** | A float switch reports one bit at one height: it can say "empty" but not "did this watering actually draw water." Continuous level lets us split the memo's single *delivery fault* row into **pump/line failure** (level unchanged) vs. **leak or runoff** (level dropped, soil dry), and warn *before* the tank is empty. |
| Capacitive soil sensor | **Resistive probe from the kit** | On hand and verified working at M2. The project runs about a month, so corrosion is managed by powering the probe only during reads. The memo's risk (readings reliable enough to diagnose from) still applies; calibration on the real pot and mix is unchanged. |
| ADS1115 or MCP3008 ADC (to be ordered) | **Arduino Uno as a USB ADC** | The Uno from the kit gave us a working analog path for M2 with no new parts. It sends raw readings only; **all decisions stay on the Pi**. **[TEAM]** confirm with the TA, or switch to an MCP3008 if the Uno isn't allowed. |
| Raspberry Pi 5 | **Raspberry Pi 3** | Budget: the Pi 3 was the more affordable option. The design fits either board, and nothing depends on Pi 5-only features. At 2 Hz of sensor data the Pi 3 has plenty of headroom; the cost is slower on-device builds. |
| Pump and/or solenoid valves | **Pump only** (on order; simulated until it arrives) | One actuator is enough for one pot per device. |
| No run-time limit stated | **Hard 10-minute cap per pump run** | Backs up the memo's rule that a hung process must never leave water running (§3). |


---

## 11. What the M2 design got wrong (changelog to M4/M5)

Sections 1–10 are the M2 design with small M3 updates. This section records where the build ended
up differently and why. Where something is not built yet it says so; nothing here is a Pi
measurement unless it says it is.

| M2 said | What we built / decided | Why |
|---|---|---|
| State machine `IDLE → NEEDS_WATER → WATERING → VERIFYING`, with `FAULT_*` states (§3) | Engine phases `IDLE → DRY_DWELL → START_REQUESTED → WATERING → VERIFYING → IDLE`, plus `LOCKOUT` (`src/analysis/engine.h`). Transient problems (stale sensor, no echo, soil rail, reservoir low, warm-up after start, rate limit, daily cap) are **block bits**, not states: they clear on their own. Faults that need a person are **lockout reasons** (`PUMP_NO_FLOW`, `LEAK_OR_PROBE_OUT`, `LEVEL_NOT_TRACKING`, `PUMP_TIMEOUT`, `UNFINISHED_WATERING`, `ACTUATOR`, `UNEXPECTED_PUMP`, `INTERNAL`, `TOO_MANY_INCONCLUSIVE`). | One `FAULT_*` state could not say whether the problem clears by itself. `START_REQUESTED` exists because "we asked for the pump" and "pump control says it is running" are different facts; a start that is never confirmed is an actuator fault. |
| Verification table with five outcomes, including `CHANNELING` (§3) | `OK`, `PUMP_NO_FLOW`, `LEAK_OR_PROBE_OUT`, `LEVEL_NOT_TRACKING`, `INCONCLUSIVE`, `CANCELLED`. `CHANNELING` is reserved but not implemented. Three `INCONCLUSIVE` in a row lock out. | We have never recorded a channeling episode, so there is nothing to tune a detector against. Small or noisy changes needed their own answer instead of being forced into a fault. |
| Drying-rate slope to predict the next watering (§3) | Not built. | Not needed for a safe decision; would need real drying data. |
| Pump cap enforced by a hub `timerfd`, with the supervisor killing the hub (§3) | Pump control (`src/actuator/pump.c`) enforces the 10-min cap (`CFG_PUMP_CAP_MS`) and switches OFF by itself if the hub goes quiet (`CFG_PUMP_HUB_TIMEOUT_MS`, 5 s). `pumpd` runs it as its own process (PR #7). The hub talks to pumpd over a socket and never touches the relay (PR B). **Outstanding:** pumpd killed or hung leaves the relay latched; needs a fail-OFF relay circuit, verified on hardware. The supervisor (M5) starts pumpd, hub, sampler and plantweb in order and restarts them with backoff, and kills a child whose heartbeat stops, but does not track the pump cap itself: pumpd is the only process that drives the relay (docs/pumpd.md). | `it_engine.sh` scenario 3 showed that with pump control inside the hub, `kill -9` of the hub left the (simulated) relay ON until the next hub start. A cutoff living in the process it protects against cannot work. |
| An unfinished watering locks out "until a human acknowledges" (§7) | Lockouts survive restarts by replaying the whole log. Acknowledging needs two durable records, `ACK` then `ACK_SAVED`, and replay clears a lockout only for that adjacent pair (PR #9, open). `plantctl ack` sends `MSG_ACK`, accepted only from the hub's own uid (PR #10, draft). | A failed `fdatasync` can leave the ACK on disk anyway; with one record, a restart could clear a lockout nobody had confirmed. Reproduced in a test before the fix. |
| Event records only "intent / complete / diagnosis" (§4) | Engine event kinds 5–11 in the log: `WATER_INTENT`, `DIAG`, `LOCKOUT`, `ACK`, `PHASE`, `BLOCKS`, `ACK_SAVED` (`docs/engine-hub-integration.md` §1). | Restart replay and `plantctl status` need the engine's decisions, not only its samples. |
| Restarts: restore "when it last watered" (§2 D) | Replay rebuilds the rate limit, daily cap and lockouts. Reboots are detected where `CLOCK_MONOTONIC` goes backwards in the log, and boots are joined with downtime counted as zero. | The first rule (treat any "future" time as now) was safe but starved the plant: 3 of 18 possible waterings over a simulated 6 days. The lower-bound rule gave 15 of 18, limits never exceeded (`test_watering`). |
| 30-day raw retention, hourly rollups, rotation, a disk-free check (§4, §7) | Not built. One append-only file; startup replays all of it. | Out of time. ~5.5 MB/day is fine for the soak; a long-running device needs segments or checkpoints. |
| Supervisor heartbeat text log `plant.log` (§4) | Supervisor built (M5): start/stop/logging, restarts with backoff, start order, heartbeat watchdog (pumpd, hub, sampler and plantweb each beat on `--heartbeat-fd`), and the soak log `DIR/plant.log`: one key=value line per process every `CFG_STATUS_PERIOD_MS` (1 min) with RSS, CPU and the latest heartbeat, plus start/exit/HUNG/restart lines. **No rotation** (about 2 MB for 48 h). | Rotation isn't needed for the 48 h soak; field meanings in EVALUATION.md §2. |
| An exact soil reading of 0 treated as ordinary data | An exact 0 raises the `SOIL_RAIL` block at once (§7 note). | M3 showed the probe reads 0 in air, so a pulled probe looks like very dry soil. |
| `make check-boundary` (§9) | Not added. | The boundary is still true (no network *clients* in `src/`; Python only in `tools/`), but there is no make target for it. The only network code is `plantweb` (`src/web/`, M5), which listens on the LAN and never connects out. |
| HC-SR04 moves to Pi GPIO with its own sampler (§1) | Still on the Uno, one sampler for both sensors. | Not needed for the two-sensor pipeline; one less moving part before the soak. |
| Ownership: Sam on store and hub (§8, M2) | Store, sampler and hub receive path: Jim. Watering engine (`src/analysis`), `src/hub/water.c`, pump control and `pumpd`, `plantctl status` / `ack`: Sam. Sam edited `hub.c`/`msg.h` for `MSG_ACK` with Jim as reviewer (PR #10). **[TEAM]** Jim to confirm. | Matches who wrote what (git history). |

**Still placeholders:** every `CFG_ENG_*` threshold marked `UNMEASURED` in `src/common/config.h`
(soil dry/wet bands, tank distances, dose, verify window, noise levels). They must be calibrated on
the real pot and tank before any accuracy claim. **The pump is still simulated.**
