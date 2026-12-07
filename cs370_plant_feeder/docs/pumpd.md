# pumpd: pump control as its own process

`src/pumpd/pumpd.c` runs the existing pump controller (`src/actuator/pump.c`, **unchanged**) in its own process, with its own 100 ms loop. Its job is to switch the pump **OFF when the hub dies, hangs or misbehaves, without the hub's help**.

**Status:**
- **Simulated relay only** (`--sim`: `DIR/pump.sim`).
- The hub uses pumpd (PR B): pumpd is the only process that writes the relay. See docs/engine-hub-integration.md §6a.
- Tested on the Pi with the simulated relay: `make test`, and a hub frozen 3 s into the production 20 s dose (relay OFF 4957 ms later, HUB_SILENT).
- **OUTSTANDING (hardware): if pumpd itself is killed or hangs, the relay keeps its last state.** Nothing in software can switch it off then. Only the supervisor (restarting pumpd, which switches OFF first) and a relay circuit that goes OFF when its GPIO is not driven cover it, and the second must be verified on the bench. Until the relay is shown to turn OFF when control is lost, the physical system is **not** safe for unattended operation.

Items marked ⚑ need Jim's agreement.

## Launch (for the supervisor)
```
pumpd --sim [-d DIR] [--heartbeat-fd N]
```
| | |
|---|---|
| `--sim` | Required. Selects the SIMULATED relay. ⚑ The GPIO backend will add its own flag (for example `--gpio …`). Without a backend flag, pumpd refuses to start. |

**Where the GPIO backend plugs in:** `open_relay()` in pumpd.c is the only code that knows which relay is used. A GPIO backend implements the existing `struct pump_backend` (`int set(void *ctx, bool on)`, returning 0 or -1) and adds a flag and a branch there. Nothing in `pump.c`, the protocol or the rest of pumpd changes. `pump_simfile.c` stays a separate, simulated-only file.
| `-d DIR` | Data dir. Default: `~/plant-data`. |
| `--heartbeat-fd N` | Optional. ⚑ Proposal: one status line a second on fd N (see below). |

- Runs in the foreground, never forks, and logs to **stderr** with no timestamps. ⚑ The supervisor should capture stderr and add timestamps.
- All file descriptors are close-on-exec, apart from the heartbeat fd, which the supervisor passes in.
- ⚑ **Start order:** start pumpd before the hub, or at the same time. The hub will retry the connection, but can't water until it is connected.

## Startup order
1. Take `DIR/pumpd.lock` (flock). If another pumpd holds it, **exit 1 without touching the relay**.
2. **Relay OFF** (`pump_init`). If OFF can't be confirmed, pumpd keeps running in FAULT: it retries OFF on every tick and refuses every START.
3. Listen on `DIR/pumpd.sock` (mode 0600). A socket file left behind by a dead pumpd is replaced.

## Signals and exit codes
| | |
|---|---|
| SIGTERM / SIGINT | Relay OFF, the hub is told `STOPPED SHUTDOWN`, the socket is removed. Then exit **0**, or exit **3** if the relay couldn't be confirmed OFF. Takes well under the 3 s `CFG_STOP_GRACE_MS`. |
| exit 1 | Bad arguments, or another pumpd holds the lock. |
| exit 2 | A system call failed (lock, socket, bind, poll). |
| SIGKILL | The relay **keeps its last state** until the next pumpd starts and switches it OFF first. ⚑ Restart pumpd quickly (about 1 s backoff). ⚑ The real relay must be wired to go **OFF when its GPIO pin isn't driven**. |

⚑ **pumpd is the only process that drives the relay pin.** The supervisor never touches the GPIO itself. If pumpd hangs, the supervisor kills it with SIGKILL and restarts it; the hardware default (OFF) is the backstop. This replaces DESIGN §3/§7, which say the supervisor drives the relay OFF.

## Heartbeat (⚑ proposal; one mechanism for every daemon)
With `--heartbeat-fd N`, pumpd writes one line a second without ever blocking:
```
pumpd pid=1234 state=OFF hub=up runs=3 rejected=0 protocol_errors=0 drops=1 drops_while_on=0
```
The suggested supervisor setup:
- create a pipe, and pass its write end as fd N;
- no line for `CFG_HEARTBEAT_TIMEOUT_MS` (5 s) means pumpd is hung: SIGKILL and restart;
- copy one line a minute, plus RSS from `/proc/<pid>/status`, into the heartbeat log.

If Jim chooses a different mechanism (DESIGN mentions "heartbeat on socket"), only `heartbeat()` in pumpd.c changes.

**Shared helper (Jim, first supervisor step):** `src/common/heartbeat.{h,c}` does the same job for every daemon: `hb_init(&hb, fd)` (fd -1 = off; sets `O_NONBLOCK`) and `hb_beat(&hb, now_ns, fmt, ...)`, at most one line per `CFG_HEARTBEAT_PERIOD_MS` (1000), skipping a beat when the pipe is full and turning off on any other write error. Daemons must ignore SIGPIPE (`hb_init` warns if they don't). Tested in `tests/test_heartbeat.c`. **pumpd, hub and sampler don't use it yet**: pumpd keeps its own `heartbeat()` for now, and switching it over is Sam's call.

## Hub <-> pumpd protocol (`src/pumpd/pumpmsg.h`, ⚑ to agree)
- **Socket:** `AF_UNIX SOCK_SEQPACKET`, one 16-byte `struct pumpmsg` per packet.
- **Every message is checked** for length, magic, version, type, direction and zero padding.

| Direction | Message | Fields |
|---|---|---|
| hub → pumpd | `HELLO` | value = hub pid. Must be the first message, within 1 s. |
| hub → pumpd | `START` | seq, value = dose ms |
| hub → pumpd | `STOP` | seq |
| hub → pumpd | `ALIVE` | sent at least once a second |
| pumpd → hub | `WELCOME` | state |
| pumpd → hub | `REJECT` | value = BUSY / NOT_OWNER / NO_HELLO |
| pumpd → hub | `STARTED` | seq of the START |
| pumpd → hub | `STOPPED` | seq, value = ran ms, why (`enum pump_end`), state |

Client code for the hub: `src/pumpd/client.{h,c}`.

## Safety rules (each one tested in `tests/it_pumpd.sh`)
- **One hub at a time.** A connection is accepted only from the same user (`SO_PEERCRED`) and only while no other connection exists. Otherwise it gets `REJECT BUSY`, and the running dose is untouched. A hub is trusted only after a valid `HELLO`.
- **Any problem with the hub's connection drops it, and dropping it stops the pump.** Problems include:
  - the hub closes the connection or dies;
  - a receive or send error, including a full send buffer (the hub isn't reading);
  - an invalid or short message;
  - a second `HELLO`.

  A new hub always starts with the pump OFF.
- **Hub silence:** pump.c's own timer turns the pump OFF after `CFG_PUMP_HUB_TIMEOUT_MS` (5 s) without a message from the hub, and pumpd checks it every 100 ms on its own. **Only valid messages from the hub that said HELLO reset it.** pumpd calls `pump_start`, `pump_stop` and `pump_hub_alive` in exactly one place, after the message checks and the HELLO check. Connection attempts, rejected clients and malformed packets never reset it (tested).
- **pump.c's rules are unchanged:** the dose, the 10-minute cap, START refused unless OFF with 0 < dose < cap, and a FAULT latch if an OFF fails.
- **Delivery is never assumed.** The safety rules are local to pumpd. A hub that misses `STARTED` or `STOPPED` finds out through the engine's own start and stop timeouts.
