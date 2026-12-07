# plantweb: the status page

A small **read-only** web page that shows the plant's state on the LAN, from a phone or a laptop.
Source: `src/web/` (`plantweb.c` the server, `webstate.c` reading the log, `webpage.c` the HTML).
Tested by `tests/it_plantweb.sh`, in a Linux container only. **Not run on the Pi yet.**

## Run it
```
make
build/bin/plantweb                     # data dir ~/plant-data, port 8370
build/bin/plantweb -d DIR -p PORT      # another data dir or port
```
Then open `http://<pi-ip>:8370/` (`hostname -I` on the Pi gives the address). The page reloads
itself every 5 s. Stop it with Ctrl-C or SIGTERM (exit 0).

| option | meaning |
|---|---|
| `-d DIR` | data dir (default `~/plant-data`): reads `plant.plog`, `LOCK` and `plant.log` there |
| `-p PORT` | TCP port, all IPv4 interfaces (default `CFG_WEB_PORT`, 8370) |
| `--heartbeat-fd N` | one line a second to fd N for the supervisor, the first once it is listening: `plantweb pid= records= clients= accepted= requests= pages= not_found= dropped=` |

Exit codes: 0 after SIGTERM/SIGINT, 1 bad arguments, 2 it can't listen (e.g. the port is taken).

## What it does and doesn't do
- **Read-only.** It opens `plant.plog` and `plant.log` read-only and checks `LOCK` the way
  `plantctl status` does. It never writes anything, never talks to the hub or pumpd, and the
  page has no buttons. A lockout is still cleared only with `plantctl ack REASON`.
- **One page**, `GET /`. Anything else (other paths, other methods) gets 404.
- **Self-contained:** one inline `<style>`, no JavaScript, no images, no fonts or anything else
  from the internet (CLAUDE.md: no network calls except our own LAN page).
- **No login and no HTTPS.** Anyone on the LAN can read the page. It shows nothing but the plant's
  state and the data dir path.

## What the page shows
- **Banner**, the first that applies:
  1. **LOCKED OUT** (red): the reason, since when, and `plantctl ack REASON`.
  2. **BLOCKED** (yellow), with why: no log yet, still reading the log, the hub isn't running,
     an engine block (each one explained), no engine state logged since the hub started, or a
     sensor reading older than 10 s.
  3. **WATERING** (blue): a watering in progress.
  4. **OK** (green): only when none of the above apply. The line under it is the engine's phase.
- **Soil** and **Tank**: the latest reading (tank: distance to the water, or "no echo") and its
  age. Older than `CFG_WEB_STALE_MS` (10 s), or from an earlier boot: grey, dashed, "stale".
- **Last watering**: when, the dose asked for, and the diagnosis that closed it.
- **Processes**: pumpd, hub, sampler and plantweb from the supervisor's soak log `plant.log`
  (only when the supervisor runs them): running or how it exited, uptime, restarts, and how old
  that line is. Status lines come once a minute, so a row turns grey after two minutes.
- **Footer**: pump **SIMULATED**, and when the page was made.

The engine state (lockout, phase, last watering) uses the same rules as `plantctl status`. If
the two ever disagree, that's a bug: `plantctl status` is the reference.

## How it keeps from hanging
- One `poll()` loop, every socket non-blocking and close-on-exec, SIGPIPE ignored, SIGTERM
  through a signalfd.
- At most 16 clients (`CFG_WEB_MAX_CLIENTS`); more wait in the listen backlog.
- A client must send its request and read the reply within 3 s (`CFG_WEB_CLIENT_TIMEOUT_MS`), or
  it's dropped. A request of 2048 bytes or more (`CFG_WEB_REQ_MAX`) is dropped at once.
- The log is read incrementally: only new records, at most 20000 per pass
  (`CFG_WEB_READ_CHUNK`), so a long log is caught up over several passes while the loop keeps
  serving and beating. A 400k-record log took about 1 s in the container. **UNMEASURED on the
  Pi.**

## Screenshots
From the container (headless Chromium, fixture logs, **not real readings**):
- phone, 390 px: [OK](evidence/plantweb/plantweb-ok-390.png),
  [LOCKED OUT, tank reading stale](evidence/plantweb/plantweb-locked-390.png)
- desktop, 1280 px: [OK](evidence/plantweb/plantweb-ok-1280.png)
