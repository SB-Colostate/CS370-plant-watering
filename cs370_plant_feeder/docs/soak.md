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
1. All three children started, in order, and the pump is labeled SIMULATED:
   ```
   journalctl --user -u plant-supervisor --no-pager | grep -E 'started (pumpd|hub|sampler)|ready after|SIMULATED'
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
4. A status round every minute, one line each for pumpd, hub, sampler and supervisor:
   ```
   grep -c 'kind=status name=supervisor ' ~/plant-data/plant.log     # about one per minute so far
   tail -n 4 ~/plant-data/plant.log
   ```
   Each line has `running=1`, an `rss_kb` above 0 and, for the children, a heartbeat after `hb=`.
   For the sampler, `frames_ok` should rise between rounds and `send_drops` stay 0.
5. Nothing was killed or restarted:
   ```
   grep -E 'kind=(hung|exit|restart)' ~/plant-data/plant.log      # expect no output
   ```
6. The hub is logging and the engine is running:
   ```
   build/bin/plantctl status
   build/bin/plantctl tail 10
   ```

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
   df -h ~ | tail -n 1            # free space: the soak log is about 2 MB, plant.plog about 11 MB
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
   tail -n 4 ~/plant-data/plant.log
   grep -cE 'kind=(hung|exit|restart)' ~/plant-data/plant.log
   ```
   Note the time and anything odd. Don't fix things mid-run unless the hardware is at risk: a
   fix restarts the clock.
5. After 48 h, stop it and check it stopped cleanly (as in practice step 9):
   ```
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
`plant.log`, `plant.plog`, `plantctl status` and `plantctl tail` output, the unit's journal, the
commit and `git status`, and `uname`, uptime and free disk. Its last lines say what it wrote.

Before committing anything from that folder:
- **Read the files.** The repo is public. Paths in `plant.log` and the journal show your username
  and hostname; remove anything you don't want published.
- **`plant.plog` is never committed:** `.gitignore` has `docs/evidence/soak-*/plant.plog`
  (about 11 MB of binary, public repo). If the graders need it, it goes to **Canvas with the
  transcripts**.
- Commit the rest by name, e.g.
  `git add cs370_plant_feeder/docs/evidence/soak-<date>/plant.log ...` (never `git add -A`).

The numbers in EVALUATION.md §2 come from this folder only; §2 says which field gives which
number.
