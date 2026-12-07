# Watering engine ↔ hub/storage integration (proposal, nothing changed yet)

**Author:** Sam · **Status:** partly built on branch `sam/watering-engine`, for Jim to review before
anything is merged · **Engine:** `src/analysis/engine.h`

## Status (2026-11-16)

Everything below runs on a PC, with a **simulated** relay and a fake Uno. Nothing has run on the Pi.

**Working and tested** (`make test`; ASan + UBSan clean on x86):

| What | Where | Tested by |
|---|---|---|
| Record kinds 5–10 (§1), named by `plantctl tail` | `record.h`, `plantctl.c` (aa66ea8) | `it_plantctl_events.sh` |
| Hub startup order (§2): `store_open`, replay of the whole log, restore (the hub has no relay: pumpd switches OFF at its own start) | `hub.c` + `hub/water.c` | `it_engine.sh` |
| Output handling (§3): events saved before the request goes on | `hub/water.c` | `it_engine.sh` scenario 1 (intent logged before relay ON) |
| Main loop (§4): samples and ticks into the engine, pump reports back | `hub.c` + `hub/water.c` | `it_engine.sh` |
| Full simulated cycle ending in `DIAG OK` | real sampler, hub, store | `it_engine.sh` scenario 1 |
| Clean hub restart: history restored, no second watering | | scenario 2 |
| `kill -9` of the hub mid-dose: pumpd switches the relay OFF at once (link dropped); restarted hub locks out (`UNFINISHED_WATERING`) | | scenario 3 |
| Hub talks to pumpd (§6a): pumpd missing, hub frozen mid-dose, pumpd killed mid-dose | `hub/pumplink.c`, `hub/water.c` | `it_hub_pumpd.sh`, `test_pumplink`, `test_water_tick` |

Pump control runs in **pumpd**, its own process; the hub never opens the relay (§6a). Before that,
with pump control inside the hub, `kill -9` of the hub left the simulated relay ON until the next
hub started; now pumpd switches it OFF when the hub's connection drops, and after
`CFG_PUMP_HUB_TIMEOUT_MS` (5 s) if the hub hangs (Pi, production 20 s dose: OFF 4957 ms after the hub
was frozen).

**OUTSTANDING (hardware): if pumpd itself is killed or hangs, the relay keeps its last state.** Nothing in software can switch it off then. Only the supervisor (restarting pumpd, which switches OFF first) and a relay circuit that goes OFF when its GPIO is not driven cover it, and the second must be verified on the bench. Until the relay is shown to turn OFF when control is lost, the physical system is **not** safe for unattended operation.

**Not done yet:**
- Clearing a lockout on the Pi: `plantctl ack` → `MSG_ACK` → `water_ack()` is built and tested on
  a PC (§5), not yet run on the Pi.
- GPIO relay backend (needs the pump and the Pi).
- `plantctl status` showing the engine's phase, blocks and lockout (§7).
- On the Pi: `make test`, `make asan` (valgrind), calibration of every `CFG_ENG_*` placeholder,
  provoked episodes, power-pull trials, the 48 h soak.

The sections below are the original proposal; §1–§4 are now built as described.

## 1. New log record types (`src/store/record.h`)

The engine's events become ordinary 32-byte records: `sensor_id = SENSOR_SYSTEM`,
`flags = REC_EVENT_FLAGS(kind)`, `value` = the engine event's value, `mono_ns` = the hub's
`CLOCK_MONOTONIC` at append time, `wall_s = time(NULL)`. **No change to the record layout, CRC, or
store code.**

The event kind is the top 4 bits of `flags`, so at most 15 kinds; 1–4 are used. Proposed:

| New `REC_EV_*` | Value | Engine event | `value` field | Durable? |
|---|---|---|---|---|
| `REC_EV_WATER_INTENT` | 5 | `ENG_EV_WATER_INTENT` | dose in ms | **yes**, before the pump may start |
| `REC_EV_DIAG` | 6 | `ENG_EV_DIAG` | `enum eng_diag` | **yes** |
| `REC_EV_LOCKOUT` | 7 | `ENG_EV_LOCKOUT` | `enum eng_lock` | **yes** |
| `REC_EV_ACK` | 8 | `ENG_EV_ACK` | lock reason that was cleared | **yes** |
| `REC_EV_PHASE` | 9 | `ENG_EV_PHASE` | `enum eng_phase` | no |
| `REC_EV_BLOCKS` | 10 | `ENG_EV_BLOCKS` | block bitmask | no |
| `REC_EV_ACK_SAVED` | 11 | `ENG_EV_ACK_SAVED` | lock reason (same as the `ACK` before it) | **yes**; added for §5 |

That uses 11 of 15. "Durable" means appended with `STORE_DURABLE` (fdatasync before returning).
Every `WATER_INTENT` is closed by exactly one durable `DIAG` or `LOCKOUT`; restore relies on that.

## 2. Hub startup order (`src/hub/hub.c`)

1. Pump control forces the pump **OFF** (before anything else).
2. `store_open()` as today (it appends `START`).
3. `eng_params_default(&p); if (eng_init(&e, &p, mono_ns()) != 0) exit(EXIT_USAGE);`
4. Replay the **whole** log, oldest first, with `store_reader_open()` / `store_reader_get()`
   (the reader takes no lock, so it works while the hub holds the writer lock):
   - an event record of kind 5–10 → `eng_restore_event(&e, <matching ENG_EV_*>, r.value, r.mono_ns)`
   - **every other record** (samples, `START`, `GAP`, ...) → `eng_restore_event(&e, ENG_EV_NONE, 0, r.mono_ns)`.
     The engine uses their times to see reboots (monotonic time going backwards).
   - Do **not** filter by time or skip records: the hub cannot tell which boot a monotonic time came
     from, and dropping a `WATER_INTENT` or `DIAG` would weaken the rate limit, the daily cap, or a
     lockout.
5. `eng_restore_done(&e, &out)` and handle `out` (section 3). It may lock out
   (`UNFINISHED_WATERING`) and request STOP.
6. Bind the socket and enter the loop.

Cost to note: step 4 reads the whole file a second time (`store_open` already scans it). That's fine
for the 48 h soak (~11 MB), but at ~5.5 MB/day it grows; segments or a checkpoint record are the later fix.

## 3. Handling every engine output (`struct eng_out`)

After **every** engine call:
1. Append `out.ev[0 .. n_events-1]` **in order**, `STORE_DURABLE` where `durable` is set.
   If a durable append fails, the hub must **not** pass the request on; exit `EXIT_SYSERR` (as it
   already does on storage errors) so the pump stays off and the supervisor restarts it.
2. Only then pass `out.request` to pump control (`START` with `out.dose_ms`, or `STOP`).
3. If `out.dropped_info` or `out.dropped_critical` is nonzero, log an ERROR line (those events never
   reached the log). `dropped_critical` should never happen; the engine already turned the request into STOP.

## 4. Hub main loop

- After `store_append(&s, &r, 0)` of a sample: `eng_on_sample(&e, &r, &out)` with the record exactly as stored.
- Every loop pass (`poll` returns at least once a second): `eng_tick(&e, mono_ns(), &out)`.
- From pump control: `eng_on_watering_started(&e, now, &out)` and
  `eng_on_watering_stopped(&e, now, ran_ms, why, &out)` with `why` = `ENG_STOP_*`.

The sampler and the hub both use `CLOCK_MONOTONIC` on the same host, so sample times and hub times
can be compared directly.

## 5. Clearing a lockout (`src/common/msg.h`, `plantctl`)

`plantctl` stays read-only on the log. `plantctl ack REASON` sends one datagram to `hub.sock`; the
hub hands it to `water_ack()`.

**Built: `water_ack(w, reason)` (`src/hub/water.c`, tested in `tests/test_water_ack.c`).**
- Not locked out, or locked out for a different reason: nothing is saved or changed; one stderr
  line; returns 0 (the hub keeps running). An ACK can only clear the fault it names.
- Otherwise three steps, each only if the previous record was saved. `from_engine()` appends with
  `STORE_DURABLE` (write, then `fdatasync`) and returns the error, without acting on the request,
  if either fails; `water_ack` then returns it and the engine is **still locked out**.
  1. `eng_acknowledge()`: a durable `ACK` (value = lock reason). Still locked out.
  2. `eng_ack_saved()`: the `ACK` is confirmed durable; a durable `ACK_SAVED` (same value). Still
     locked out.
  3. `eng_ack_committed()`: the `ACK_SAVED` is saved too; only now is the fault cleared (IDLE).
- The rate limit and daily cap are deliberately **not** reset.

**Why two records (`ACK` + `ACK_SAVED`).** After a failed `fdatasync` nobody can tell whether the
record's bytes reached the medium: they may already be there, may never get there, and may be read
back (and later made durable by another sync) after a restart. So an `ACK` alone must never clear a
lockout. `ACK_SAVED` is written only after the `ACK`'s `fdatasync` returned success, so its presence
proves that. Replay (`eng_restore_event`) clears a lockout **only** for an `ACK` of the current lock
reason **immediately** followed by an `ACK_SAVED` of the same reason. An `ACK` alone, an
`ACK_SAVED` alone, a pair for another reason, mismatched reasons, or any record between the two
leaves the lockout in place.

| Failure | After a restart |
|---|---|
| `ACK` write fails, or the hub dies before writing it | locked (no `ACK`) |
| `ACK` written, its `fdatasync` fails (bytes may or may not survive) | locked (no `ACK_SAVED`) |
| `ACK` saved, the hub dies before `ACK_SAVED` | locked |
| `ACK_SAVED` write fails, or a torn record (cut by recovery) | locked |
| `ACK_SAVED` written, its `fdatasync` fails, record read back | **cleared**: accepted, because its `ACK` was already confirmed durable |
| `ACK_SAVED` written, its `fdatasync` fails, record lost | locked |

Limit: this relies on `fdatasync` success meaning the data is on the medium. A device that reports a
flush it did not do can lose both records in a power cut; the result is still locked out. Recovery
keeps only the valid prefix of the log, so an `ACK_SAVED` can never survive without the `ACK` before
it.

**Built: the message, the hub side and `plantctl ack` (`tests/it_plantctl_ack.sh`).**
- `msg.h`: `#define MSG_ACK 2`. Same 32-byte `struct plant_msg`: `type = MSG_ACK`,
  `sensor_id = SENSOR_SYSTEM`, `value` = the `enum eng_lock` being acknowledged (1..9),
  `sampler_pid` = the sender's pid (information only), `sampler_seq = 0`, `flags = 0`,
  `mono_ns` = send time (information only), padding 0.
- `hub.c`: a datagram of the right length, magic and version with `type == MSG_ACK` is handled
  **before** the sampler bookkeeping, so an ACK is never counted as a sampler restart or a gap;
  `msg_valid` stays samples-only and every other datagram takes exactly the old path.
  `handle_ack()` rejects (logged, rate-limited, counted as `acks_rejected`; nothing else happens):
  no credentials, a sender uid other than `geteuid()`, any field above out of spec, a reason
  outside 1..9. Otherwise `rc = water_ack(&w, reason)`, which decides whether it applies (locked
  out for exactly that reason at that moment). A nonzero `rc` ends the loop like a failed
  `water_on_sample` (the hub exits; the lockout survives the restart).
- **Sender check:** `hub.sock` is an unconnected `SOCK_DGRAM`, so `SO_PEERCRED` does not apply.
  The hub sets `SO_PASSCRED` and receives with `recvmsg()`: the kernel attaches every sender's
  `SCM_CREDENTIALS` (pid, uid, gid), which an unprivileged sender cannot forge. Senders need no
  change. Side effect: a sender with an unbound socket (the sampler, `plantctl`) is auto-bound to
  an abstract address; nothing uses it.
- **Socket mode:** `hub.sock` is created `0600` (`umask(0177)` around `bind()` only). Sending to a
  Unix socket needs write permission on it, so only the hub's user (and root) can send. The sampler
  must therefore run as the hub's user, as it does in every test and the run instructions (it
  shares the data directory). A process of another user cannot send samples or ACKs any more;
  before, the mode followed the umask (typically `0755`, which already denied other users).
- **`plantctl ack REASON`** (name or number; `-w ms` sets the wait, default 5000):
  1. Replays the log like `status`. No lockout → exit 5; a different reason → exit 6; no hub
     holding `LOCK` → exit 7. Nothing is sent in these cases. This check only avoids pointless
     requests; the hub decides.
  2. Notes the record count N, sends one `MSG_ACK` (send failure → exit 7).
  3. Polls the log every 50 ms for a **new** pair: an `ACK` of REASON at index ≥ N immediately
     followed by its `ACK_SAVED` → exit 0. An older pair (before N) never counts.
  4. The hub stops (releases `LOCK`) before the pair → exit 7, saying whether a lone `ACK` was
     logged. No pair in time → replays again and reports the state now: still locked → exit 8;
     otherwise 5 or 6. No reply channel: if the hub is down, nothing is applied later.
- **Races:** if the lockout changes between plantctl's check and the hub reading the message,
  `water_ack` ignores it (logged) and plantctl times out and reports the current state. Two
  concurrent `plantctl ack` for the same reason: the first clears it, the second's message is
  ignored, but the second also sees the first's new pair (index ≥ its N) and reports success,
  which is true: the lockout it named was acknowledged.

## 6. What must stay independent of the engine (pump control + supervisor)

The engine only **requests** STOP. It cannot switch anything off, and if the hub hangs it is not
called at all. So, separately from the engine:
- **Pump control** enforces its own hard cap (`CFG_PUMP_CAP_MS`, 10 min) and turns the pump OFF by
  itself if it stops hearing from the hub; OFF at start and on exit; reports
  `started` / `stopped(ran_ms, why)`.
- **The supervisor** forces the pump OFF when the hub dies or hangs (DESIGN §3, §7), without asking
  the engine.

## 6a. Pump control as built (`src/actuator/pump.{h,c}`, simulated backend only)

Pure logic with its own rules (OFF at init and shutdown, 10-minute cap from relay-on, OFF after
`CFG_PUMP_HUB_TIMEOUT_MS` (5 s) without word from the hub, START refused unless OFF with
0 < dose < cap, latched FAULT if an OFF fails). The relay is switched through a backend; only
`pump_sim.c` (SIMULATED) exists until there is hardware to test GPIO on. It does not include
any engine header. The hub glue maps its reports onto the engine:

| `pump_report` | Engine call |
|---|---|
| `STARTED` | `eng_on_watering_started()` |
| `STOPPED`, `DOSE_DONE` | `eng_on_watering_stopped(..., ENG_STOP_DOSE_DONE)` |
| `STOPPED`, `STOPPED` | `... ENG_STOP_REQUESTED` |
| `STOPPED`, `CAP` | `... ENG_STOP_CAP` |
| `STOPPED`, `HUB_SILENT` / `SHUTDOWN` / `SWITCH_FAILED` / `REFUSED` | `... ENG_STOP_ACT_FAIL` |

**As built (PR B):** pump control runs in pumpd (docs/pumpd.md); the hub's side is
`src/hub/pumplink.c`, used by `hub/water.c`:
- The hub connects to `DIR/pumpd.sock` (HELLO, WELCOME), sends `ALIVE` every 500 ms, and passes engine
  requests on as `START` / `STOP`. `STARTED` / `STOPPED` are matched to the open run by seq and map as
  in the table above. Anything else is logged and ignored.
- While pumpd is not connected (not started yet, restarting, or its pump in FAULT), the engine has
  the non-safety block `ENG_BLK_PUMP_UNAVAILABLE` (0x100): no new watering. The hub retries every second.
- If the link drops while a run is open, the engine gets `ENG_STOP_ACT_FAIL`: an `ACTUATOR` lockout,
  because nobody can say whether pumpd switched OFF or died with the relay ON.
- When pumpd reports a run ended, the hub logs `WATER_END` durably (record kind 12: value = ran ms in
  the low 24 bits, pump_end reason in the top 8) before telling the engine. Each watering counts
  `max(dose, ran)` against the daily cap, live and on replay. WATER_END never closes a WATER_INTENT
  and never clears a lockout, so a missing or corrupt one cannot free capacity or clear a fault (a
  missing one counts the dose; an unreadable runtime counts the full cap).
- The hub-silence cutoff works against a hung hub because pumpd has its own 100 ms loop.

**OUTSTANDING (hardware): if pumpd itself is killed or hangs, the relay keeps its last state.** Nothing in software can switch it off then. Only the supervisor (restarting pumpd, which switches OFF first) and a relay circuit that goes OFF when its GPIO is not driven cover it, and the second must be verified on the bench. Until the relay is shown to turn OFF when control is lost, the physical system is **not** safe for unattended operation.

## 7. Smaller items

- `plantctl tail/status`: names for kinds 5–10, and in `status` the latest phase, blocks, lockout or
  ACK, and diagnosis.
- `msg.h` comment says the level value is "level in mm"; it is the HC-SR04 **distance** in mm
  (larger = less water). Suggest fixing the comment.
- A hub integration test (`tests/it_engine.sh`) with shortened test timings, labelled as such.

## 8. Decisions for Jim and Sam

1. The record kind numbers in §1.
2. Who writes the `hub.c` changes (§2–4) and who reviews.
3. `MSG_ACK` (§5), or another way to clear a lockout.
4. Where pump control lives: its own process under the supervisor (recommended, §6a) or inside
   the hub; and how it talks to the hub (a second socket, or extend `msg.h`).
5. Whether replaying the whole log at startup (§2 step 4) is acceptable for now.
