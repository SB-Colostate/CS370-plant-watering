# Soak runbook: 48 h on the Pi (SIMULATED pump)

**Status:** written and checked in a Linux container on Jim's Mac. **None of these steps has been
run on the Pi yet, and neither has `tools/soak.sh`** (it was tested in the container with stand-ins
for systemd and the Uno; the PR that added it says exactly what). If a step doesn't do what it says
here, write down what it did instead (EVALUATION.md is only ever filled in from what really
happened).

The pump stays **SIMULATED** for the whole soak (`--sim`: pumpd's relay is the file
`~/plant-data/pump.sim`). Say so wherever a result from this run is reported.

**The soil is kept wet for the 48 h**, so no waterings are expected: the soak tests that the
processes run, log and recover for 48 h, not the watering itself. A watering during the soak would
be a result to report, not a failure to hide.

**Nobody runs `make test` or any test on the Pi during the soak.** `tests/it_supervisor.sh` opens
the real Uno port (for a user in `dialout`) and would take frames from the running sampler. The same
goes for `make`, `git pull` and `tools/soak.sh preflight` (its 15 s sampler read): all of them
before `start` or after `end`, never in between.

All commands run on the Pi, as you (not root), from `~/CS370-plant-watering`, unless they say
`sudo`. The clone must be exactly `~/CS370-plant-watering` (case-sensitive): the unit's
`ExecStart` hard-codes that path.

## Quick path
Each step below is explained in the numbered sections.
```
tools/soak.sh install        # once: install and enable the unit, enable linger (asks for sudo)  §4
tools/soak.sh preflight      # read-only checks; every line ok or warn                         §3
tools/soak.sh practice       # guided practice run with the real unit, then reboot               §5
tools/soak.sh practice-after-reboot                                                              §5
tools/soak.sh start          # T0: starts the 48 h and prints the schedule with clock times      §6
tools/soak.sh check          # every 12 h                                                        §6
tools/soak.sh fault-unplug   # at T0+20h: unplug the Uno ...                                     §6
tools/soak.sh fault-replug   # ... and 10 min later plug it back in                              §6
tools/soak.sh note "text"    # anything you notice, timestamped into ~/soak-notes.txt
tools/soak.sh end            # after 48 h: saves the page, stops, collects the evidence           §6, §7
```

## 1. Get the code
Everything is merged: use `main`, at a commit you write down.
```
cd ~/CS370-plant-watering
git fetch origin
git checkout main
git pull --ff-only
git log -1 --oneline        # write this hash down: the soak log must show the same one
git status --short          # should be empty: rev= in the soak log can't show local changes
```
It must be 9460a55 or later, and include `tools/soak.sh`. `preflight` checks that you are on
`main`, clean, and at `origin/main`.

## 2. Build and test
```
make
make test                   # required: must end with ALL TESTS PASSED (build)
```
If it fails, stop here: the soak only counts on code that passed `make test` on the Pi.

`make asan` (UBSan, plus valgrind memcheck) needs valgrind, which is not installed on plantpi. Run
it only if valgrind is installed (`sudo apt install valgrind`); it must then end with
`ALL TESTS PASSED (build-asan)`. It already passed off the Pi: UBSan + valgrind,
`ALL TESTS PASSED (build-asan)`, x86 Ubuntu, gcc 13, at 9460a55, on Dec 7.

## 3. Check that you can read the Uno
`tools/soak.sh preflight` does every check in this section, and the rest of the list (repo path,
`main` at `origin/main`, build from HEAD, nothing running, port 8370 free, unit installed and
identical to `tools/plant-supervisor.service`, linger, enabled, 1 GB free, clock synced). It prints
one `ok`, `warn` or `FAIL` line each and exits 1 on any FAIL. By hand:

The service runs as **you**, so you need the serial port:
```
id -nG | tr ' ' '\n' | grep -x dialout || echo "NOT in dialout"
ls -l /dev/serial/by-id/
```
- If it prints `NOT in dialout`: `sudo usermod -aG dialout "$USER"`, then **reboot** (a user
  service only gets the new group once your user manager restarts, and a reboot is the sure way).
  Run the `id` line again afterwards.
- The Uno must show up in `ls -l /dev/serial/by-id/` with the name in `CFG_SERIAL_DEV`
  (`src/common/config.h`): `usb-Arduino__www.arduino.cc__0043_43439343134351905243-if00`.

Quick read without the service (preflight does this for 15 s and wants at least 8 frames):
```
build/bin/sampler -p
```
You should see `soil_raw=... level=... cm` (or `level=NO_ECHO`) about once a second.

## 4. Install the service
```
tools/soak.sh install
```
It copies `tools/plant-supervisor.service` to `~/.config/systemd/user/` (an installed copy that
differs is moved aside, not deleted), runs `systemctl --user daemon-reload` and
`systemctl --user enable plant-supervisor`, and then `sudo loginctl enable-linger "$USER"` (it says
so first: sudo asks for your password) so the unit starts at boot without anyone logging in. It
does not start the unit. Running it again changes nothing.

The unit's `ExecStart` is
`%h/CS370-plant-watering/build/bin/supervisor --sim -d %h/plant-data` (`%h` is your home
directory): that is why the clone must be at `~/CS370-plant-watering`.

To read its log: `journalctl --user -u plant-supervisor`. If that shows nothing, the journal may
not be kept per user on this Pi; try `sudo journalctl _SYSTEMD_USER_UNIT=plant-supervisor.service`.
`tools/soak.sh` reads the first; when it finds nothing there, it prints `warn` and the `sudo`
command for you to check by hand, never PASS.

## 5. Practice run (about 10 min, then a reboot)
```
tools/soak.sh practice
```
It runs `preflight` first (and stops on a FAIL), needs the unit enabled (§4), then uses the **real
unit on `~/plant-data`**. It checks only the soak log lines written after its own start, prints
`PASS`/`FAIL` per step and a summary, and never deletes anything:
1. starts the unit and waits 75 s;
2. the start line says `backend=sim test_timings=0 rev=<HEAD>`; the journal shows pumpd, hub,
   sampler, plantweb started in that order; a status round has `running=1` for all four and the
   supervisor; no `kind=hung`, `exit` or `restart` lines; `curl localhost:8370/` answers 200; then
   it prints `plantctl status`;
3. `kill -9` of the sampler: `kind=exit name=sampler ... how=signal:9` and
   `kind=restart name=sampler` within 5 s;
4. asks you to **unplug the Uno** (Enter), waits 20 s: the sampler exits 3 (`how=exited:3`) and
   `plantctl status` shows `SOIL_STALE` and `LEVEL_STALE` on its `blocks:` line;
5. asks you to **plug it back in** (Enter), waits up to 75 s for a new sampler restart and the
   stale blocks to clear;
6. stops the unit and checks the journal for a clean stop (`[supervisor] stopped; exit 0`, no
   child left for SIGKILL).

Then reboot and, after logging back in over ssh, without starting anything:
```
sudo reboot
tools/soak.sh practice-after-reboot
```
It checks the unit came back by itself: active, a second `kind=start` line written by the running
supervisor, a full status round; then it stops the unit again.

**The unit stays enabled after this.** Any reboot before the soak starts it again on
`~/plant-data`. That's fine: `tools/soak.sh start` refuses to run while the unit is active and
prints the command to stop it (`systemctl --user stop plant-supervisor`); after the stop, `start`
moves everything in `~/plant-data` (the practice data included) aside.

**By hand, during the practice run** (the script doesn't do these):
- **Time to the hub's first heartbeat** (this replaces the UNMEASURED 30 s
  `CFG_HEARTBEAT_STARTUP_MS`). The hub sends its first heartbeat right after its log replay,
  which it logs:
  ```
  journalctl --user -u plant-supervisor --no-pager | grep -E '\[supervisor\] started hub pid|\[hub\] water: replayed'
  ```
  The time between those two lines (the timestamps at the start of each) is the replay time.
  Write down both times and the number of records replayed.
- **The status page on a phone and a laptop.** Status rounds come once a minute and a sampler
  frame about every second (`frames_ok` rises between rounds, `send_drops` stays 0:
  `tail -n 5 ~/plant-data/plant.log`). `hostname -I` gives the Pi's address(es). Open
  `http://<the Pi's address>:8370/` on a **phone** and on a **laptop** (on the same network as the
  Pi). On both, check it against `plantctl status` (docs/plantweb.md says what each part means):
  - soil and tank: the same values (they change every second, so close, not exact), not grey;
  - lockout: none on both, or the same reason;
  - the banner, and the line under it (write it down);
  - processes: pumpd, hub, sampler and plantweb all running;
  - the footer says pump SIMULATED and the time updates every 5 s.

  If it doesn't load: see section 8.
- **Kill the hub (practice only, never during the soak)** and watch it come back:
  ```
  pkill -9 -x hub; sleep 3
  grep -E 'kind=(exit|restart) name=hub' ~/plant-data/plant.log | tail -n 2
  ```
  Expect `kind=exit name=hub ... how=signal:9 hung=0 then=restart_in_ms:...`, then
  `kind=restart name=hub ...`.

If anything above didn't look as described, see section 8 before starting the soak.

## 6. The 48 h run
1. **Start (T0):**
   ```
   tools/soak.sh start
   ```
   - If the unit is already active (a reboot after practice started it), `start` refuses and
     prints `systemctl --user stop plant-supervisor`. Run that, then `start` again; it moves the
     data that run wrote aside with the rest.
   - It runs `preflight` and stops on any FAIL.
   - If `~/plant-data` has anything in it, it is **moved** to
     `~/plant-data-before-soak-<timestamp>` (never deleted; the practice log is in there and is
     not collected), and an earlier `~/soak-T0.txt` and `~/soak-notes.txt` likewise.
   - It writes `~/soak-T0.txt` (date, `git log -1`, `git status --short`, `df -h ~`, `uname -a`),
     starts the unit, waits 75 s and checks the start line (`test_timings=0`, `backend=sim`,
     `rev=<HEAD>`) and the first status round.
   - It prints the schedule with clock times: check-ins every 12 h, the fault at T0+20h, the end
     at T0+48h, and the command for each.
2. **Leave it alone for 48 h:** no `make`, no `make test` or other tests, no `git pull`, no
   `preflight`. The Uno stays plugged in (except the planned fault) and the pump stays SIMULATED.
   A power cut or reboot during the soak is a real event: don't restart anything by hand, write
   it down (`tools/soak.sh note "..."`); the service comes back on its own and the soak log shows
   another `kind=start` line.
3. **Check-ins** (at T0+12h, +24h, +36h; read-only):
   ```
   tools/soak.sh check
   ```
   It shows whether the unit is active, the last 5 lines of `plant.log`, the counts of
   `kind=hung`, `exit` and `restart` lines, the page's HTTP code (200), `plantctl status` and the
   time since T0, and appends a one-line summary to `~/soak-notes.txt`. Also look at the page from
   the phone: what the banner says, and whether every process row is running. Don't fix things
   mid-run unless the hardware is at risk: a fix restarts the clock.
4. **The injected fault (required):** unplug the Uno's USB cable for 10 min around T0+20h. The
   assignment requires at least one injected fault during the soak, visible in the log with
   detection, degradation and recovery. This is the planned one; the hub kill in §5 stays
   practice only.
   ```
   tools/soak.sh fault-unplug     # asks you to unplug, records the time at Enter, waits 20 s, shows the lines
   # 10 minutes later:
   tools/soak.sh fault-replug     # asks you to plug it in, records the time, waits up to 75 s
   ```
   Expected in the log (`fault-unplug` and `fault-replug` show these lines):
   - **Detection:** `kind=exit name=sampler ... how=exited:3` (3 = `EXIT_DEVICE`), with the reason
     in the journal (`[sampler] sampler: EOF on ... (unplugged?)` or `read ...: <error>`, then
     `open ...: No such file or directory` on each retry).
   - **Recovery attempts:** `kind=restart name=sampler` with the delay growing from 1 s, doubling
     to 60 s (`then=restart_in_ms:...` on each exit line); each restart fails with exit 3 while
     the Uno is out.
   - **Degradation:** within 4.5 s (`CFG_ENG_STALE_MS`) the hub blocks `SOIL_STALE` and
     `LEVEL_STALE` (`plantctl status`, `blocks:` line), so the engine will not water; no watering
     happens. The other processes keep running.
   - **Recovery:** after the replug, the next restart (at most 60 s later) keeps running and the
     stale blocks clear.
5. **End (after 48 h):**
   ```
   tools/soak.sh end
   ```
   It refuses before T0+48h unless you add `--force` (a shorter run doesn't count as the soak:
   say so if you use it). It saves the page to `~/plant-page.html` (plantweb stops with the
   supervisor), stops the unit, checks the clean-stop line in the journal, and runs
   `tools/soak_collect.sh` (§7). The unit stays enabled: if the Pi shouldn't run it at the next
   boot, `systemctl --user disable plant-supervisor`.

## 7. Collect the evidence
`tools/soak.sh end` runs this; by hand, with the supervisor stopped, from the repo:
```
tools/soak_collect.sh
```
It only reads: it never changes anything in `~/plant-data`. It copies everything into
`cs370_plant_feeder/docs/evidence/soak-<date>/` (it refuses to overwrite a folder that exists):
`plant.log`, `plant.plog`, `plantctl status` and `plantctl tail` output, the status page
(`page.html`: the live page if plantweb still runs, otherwise `~/plant-page.html` from step 6.5;
`page-source.txt` says which), `~/soak-T0.txt` and `~/soak-notes.txt`, the unit's journal, the
commit and `git status`, and `uname`, uptime and free disk. Its last lines say what it wrote.

Before committing anything from that folder:
- **Read the files.** The repo is public. Paths in `plant.log` and the journal show your username
  and hostname; remove anything you don't want published.
- **`plant.plog` is never committed:** `.gitignore` has `docs/evidence/soak-*/plant.plog`
  (about 10 MB of binary, public repo). If the graders need it, it goes to **Canvas with the
  transcripts**.
- Commit the rest by name, e.g.
  `git add cs370_plant_feeder/docs/evidence/soak-<date>/plant.log ...` (never `git add -A`).

The numbers in EVALUATION.md §2 come from this folder only; §2 says which field gives which
number.

## 8. If something goes wrong
In each case: write down what you saw and when (copy the lines), before changing anything. The
pump stays SIMULATED throughout; none of these can leave water running.

### The sampler restarts in a loop
`plant.log` keeps getting `kind=exit name=sampler ... how=exited:3` (3 = `EXIT_DEVICE`) and
`kind=restart name=sampler`, with delays growing to 60 s. The reason is in the journal, in the
sampler's own line just before each exit:
```
journalctl --user -u plant-supervisor --no-pager | grep '\[sampler\]' | tail -n 5
```
- `open /dev/serial/by-id/...: No such file or directory`: the Uno is unplugged, or shows up
  under another name. Check `ls -l /dev/serial/by-id/` against `CFG_SERIAL_DEV` (step 3).
- `open ...: Permission denied`: you are not in `dialout` (step 3; reboot after adding it).
- `no valid frame for ... ms` or `EOF on ... (unplugged?)`: the port opens but the Uno sends
  nothing usable. Stop the service and try `build/bin/sampler -p` (step 3).

Once the cause is fixed the next restart picks it up by itself (within 60 s); nothing needs
restarting. The hub keeps running meanwhile and marks the soil reading stale, so it won't water.
During the soak, a loop like this is a result to report, not something to hide.

### The hub is killed as HUNG at startup
The journal shows `hub HUNG (no heartbeat for 3xxxx ms) -> SIGKILL; no heartbeat since it
started`, and `plant.log` a `kind=hung name=hub ... hb_age_ms=-1` line. The hub sends its first
heartbeat only after replaying the whole log, and the supervisor allows
`CFG_HEARTBEAT_STARTUP_MS` (30 s, UNMEASURED) for that.
- Look for `[hub] water: replayed N records` between `started hub` and the HUNG line. If it never
  comes, the replay took longer than 30 s: check `ls -l ~/plant-data/plant.plog` and the replay
  time from practice step 2. The fix is a larger `CFG_HEARTBEAT_STARTUP_MS` in
  `src/common/config.h` (a code change: commit it, `make test`, and start the soak again).
- If the hub was killed later, while running (`hb_age_ms` 5000 or more, a heartbeat after
  `hb=`), the heartbeat line shows what it was doing: `max_sync_us` climbing to seconds means a
  slow SD card; counters that stopped moving mean a real hang. Keep both lines for the report.

### No lines in plant.log
- **No file, or the service isn't running:** `systemctl --user status plant-supervisor`. If it
  failed with "No such file or directory", the repo path on line 25 of the unit is wrong, or
  `make` hasn't been run (step 4).
- **The supervisor runs but can't write it:** the journal has one line
  `soak log .../plant.log: mkdir failed: ...`, `open failed: ...` or `write failed: ...` (it only
  says it once, then goes on supervising without the log):
  ```
  journalctl --user -u plant-supervisor --no-pager | grep 'soak log'
  ls -ld ~/plant-data ~/plant-data/plant.log
  df -h ~
  ```
  `Permission denied` usually means the data dir was made by root (e.g. an earlier `sudo` run):
  `sudo chown -R "$USER" ~/plant-data`. `No space left on device`: free some space. Then
  `systemctl --user restart plant-supervisor`.
- **Only the start line:** status lines come once a minute; wait a minute.
- **It didn't come back after a reboot:** check `loginctl show-user "$USER" -p Linger` says
  `Linger=yes` (step 4) and `systemctl --user is-enabled plant-supervisor` says `enabled`.

### The status page doesn't load
- **On the Pi itself:** `curl -s localhost:8370/ | head -n 3`. If that prints HTML, plantweb is
  fine and the problem is the network between the phone and the Pi: the phone must be on the
  same network, and some Wi-Fi networks (guest networks, campus Wi-Fi) don't let devices reach
  each other. Write down which network it was.
- **Nothing on the Pi either:** plantweb's own lines are in the journal:
  ```
  journalctl --user -u plant-supervisor --no-pager | grep -E '\[plantweb\]|plantweb \(pid' | tail -n 5
  ```
  `listen on port 8370: Address already in use` means something else holds the port (another
  plantweb started by hand?): `ss -ltnp | grep 8370`. It is restarted with backoff, like any
  child, so once the port is free it comes back by itself.
- The page is **read-only**: it never changes anything, so whatever it shows, nothing is lost by
  ignoring it. `plantctl status` is the reference if the two ever disagree (and that is a bug
  to report).
