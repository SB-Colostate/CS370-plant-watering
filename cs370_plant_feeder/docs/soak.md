# Soak runbook: 48 h on the Pi (SIMULATED pump)

**Status:** written and checked in a Linux container on Jim's Mac. **None of these steps has been
run on the Pi yet.** If a step doesn't do what it says here, write down what it did instead
(EVALUATION.md is only ever filled in from what really happened).

The pump stays **SIMULATED** for the whole soak (`--sim`: pumpd's relay is the file
`~/plant-data/pump.sim`). Say so wherever a result from this run is reported.

All commands run on the Pi, as you (not root), from `~/CS370-plant-watering`, unless they say
`sudo`.

## 1. Get the code
Nothing in this stack is merged yet, so use the top branch (it contains all the others):
```
cd ~/CS370-plant-watering
git fetch origin
git checkout jim/soak-runbook
git pull --ff-only
git log -1 --oneline        # write this hash down: the soak log must show the same one
git status --short          # should be empty: rev= in the soak log can't show local changes
```

## 2. Build and test
```
make
make test                   # must end with: ALL TESTS PASSED (build)
make asan                   # needs valgrind (sudo apt install valgrind); must end with: ALL TESTS PASSED (build-asan)
```
If either fails, stop here: the soak only counts on code that passed both on the Pi.

## 3. Check that you can read the Uno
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

Quick read without the service (Ctrl-C after a few lines):
```
build/bin/sampler -p
```
You should see `soil_raw=... level=... cm` about once a second.

## 4. Install the service
The unit file is `tools/plant-supervisor.service`. It assumes the repo is at
`~/CS370-plant-watering`. **If it isn't, change this one line (line 25) in your copy:**
```
ExecStart=%h/CS370-plant-watering/build/bin/supervisor --sim -d %h/plant-data
```
(`%h` is your home directory.) Then:
```
mkdir -p ~/.config/systemd/user
cp tools/plant-supervisor.service ~/.config/systemd/user/
systemctl --user daemon-reload
sudo loginctl enable-linger "$USER"     # so it starts at boot without anyone logging in
```
Don't `enable` it yet: the practice run starts it by hand.

To read its log: `journalctl --user -u plant-supervisor`. If that shows nothing, the journal may
not be kept per user on this Pi; try `sudo journalctl _SYSTEMD_USER_UNIT=plant-supervisor.service`.

## 5. Practice run (15 min)
Start it and note the time:
```
date; systemctl --user start plant-supervisor
systemctl --user status plant-supervisor --no-pager     # active (running)
```

**Right after start (first minute):**
1. All four children started, in order (pumpd, hub, sampler, plantweb), and the pump is
   labeled SIMULATED:
   ```
   journalctl --user -u plant-supervisor --no-pager | grep -E 'started (pumpd|hub|sampler|plantweb)|ready after|SIMULATED'
   ```
2. **Time to the hub's first heartbeat** (this replaces the UNMEASURED 30 s
   `CFG_HEARTBEAT_STARTUP_MS`). The hub sends its first heartbeat right after its log replay,
   which it logs:
   ```
   journalctl --user -u plant-supervisor --no-pager | grep -E '\[supervisor\] started hub pid|\[hub\] water: replayed'
   ```
   The time between those two lines (the timestamps at the start of each) is the replay time.
   Write down both times and the number of records replayed.
3. The start line of the soak log:
   ```
   head -n 1 ~/plant-data/plant.log
   ```
   It must say `kind=start ... backend=sim test_timings=0 rev=<the hash from step 1> dir=...`.
   `test_timings=1` means `-t` was used: that run doesn't count.

**After 3 minutes:**
4. A status round every minute, one line each for pumpd, hub, sampler, plantweb and supervisor:
   ```
   grep -c 'kind=status name=supervisor ' ~/plant-data/plant.log     # about one per minute so far
   tail -n 5 ~/plant-data/plant.log
   ```
   Each line has `running=1`, an `rss_kb` above 0 and, for the children, a heartbeat after `hb=`.
   For the sampler, `frames_ok` should rise between rounds and `send_drops` stay 0.
5. Nothing was killed or restarted:
   ```
   grep -E 'kind=(hung|exit|restart)' ~/plant-data/plant.log      # expect no output
   ```
6. The hub is logging and the engine is running, and the status page says the same:
   ```
   build/bin/plantctl status
   build/bin/plantctl tail 10
   hostname -I                  # the Pi's address(es)
   ```
   Open `http://<the Pi's address>:8370/` on a **phone** and on a **laptop** (on the same
   network as the Pi). On both, check it against `plantctl status` (docs/plantweb.md says what
   each part means):
   - soil and tank: the same values (they change every second, so close, not exact), not grey;
   - lockout: none on both, or the same reason;
   - the banner, and the line under it (write it down);
   - processes: pumpd, hub, sampler and plantweb all running;
   - the footer says pump SIMULATED and the time updates every 5 s.

   If it doesn't load: see section 8.

**Fault spot-check (practice only, never during the soak):**
7. Kill the hub and watch it come back:
   ```
   pkill -9 -x hub; sleep 3
   grep -E 'kind=(exit|restart) name=hub' ~/plant-data/plant.log | tail -n 2
   ```
   Expect `kind=exit name=hub ... how=signal:9 hung=0 then=restart_in_ms:1000`, then
   `kind=restart name=hub ...`.

**Boot test:**
8. Enable it, reboot, and check it came back without logging in on the console:
   ```
   systemctl --user enable plant-supervisor
   sudo reboot
   # after the reboot, over ssh:
   systemctl --user status plant-supervisor --no-pager
   grep -c 'kind=start' ~/plant-data/plant.log      # one more than before the reboot
   ```

**End of the practice run (after about 15 min):**
9. Stop it and check it stopped cleanly:
   ```
   systemctl --user stop plant-supervisor
   journalctl --user -u plant-supervisor --no-pager | tail -n 8
   ```
   Expect each child `exited 0 (EXIT_OK); not restarted (stopping)` and
   `[supervisor] stopped; exit 0`, with no `SIGKILL`.
10. Put the practice log aside so the soak log holds only the real run:
    ```
    mv ~/plant-data/plant.log ~/plant-data/plant.log.practice
    ```

If anything in 1-9 didn't look as described, see section 8 before starting the soak.

## 6. The 48 h run
1. Check the starting point and write it down (date, time, the hash from step 1):
   ```
   date; git log -1 --oneline; git status --short
   df -h ~ | tail -n 1            # free space: the soak log is about 2 MB, plant.plog grows about 10 MB in 48 h
   ls -l ~/plant-data/plant.plog  # size before the run
   ```
2. Start it (it is enabled since the practice run, so it would also start after a reboot):
   ```
   systemctl --user start plant-supervisor
   head -n 1 ~/plant-data/plant.log     # kind=start ... test_timings=0 rev=<that hash>
   ```
3. Leave it alone for 48 h: no `make`, no `git pull`, no fault tests. The Uno stays plugged in and
   the pump stays SIMULATED. A power cut or reboot during the soak is a real event: don't restart
   anything by hand, write down when it happened; the service comes back on its own and the soak
   log shows a second `kind=start` line.
4. Check-ins (about every 12 h; read-only):
   ```
   systemctl --user is-active plant-supervisor
   tail -n 5 ~/plant-data/plant.log
   grep -cE 'kind=(hung|exit|restart)' ~/plant-data/plant.log
   curl -s -o /dev/null -w '%{http_code}\n' localhost:8370/     # 200: the status page is up
   ```
   Also look at the page from the phone: what the banner says, and whether every process row
   is running. Note the time and anything odd. Don't fix things mid-run unless the hardware is at risk: a
   fix restarts the clock.
5. After 48 h, save the status page (plantweb stops with the supervisor, and
   `tools/soak_collect.sh` falls back to this copy), then stop it and check it stopped cleanly
   (as in practice step 9):
   ```
   curl -s localhost:8370/ > ~/plant-page.html
   date; systemctl --user stop plant-supervisor
   journalctl --user -u plant-supervisor --no-pager | tail -n 8
   ```
   Then `systemctl --user disable plant-supervisor` if the Pi shouldn't run it at the next boot.

## 7. Collect the evidence
With the supervisor stopped, from the repo:
```
tools/soak_collect.sh
```
It only reads: it never changes anything in `~/plant-data`. It copies everything into
`cs370_plant_feeder/docs/evidence/soak-<date>/` (it refuses to overwrite a folder that exists):
`plant.log`, `plant.plog`, `plantctl status` and `plantctl tail` output, the status page
(`page.html`: the live page if plantweb still runs, otherwise `~/plant-page.html` from step 6.5;
`page-source.txt` says which), the unit's journal, the commit and `git status`, and `uname`,
uptime and free disk. Its last lines say what it wrote.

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
