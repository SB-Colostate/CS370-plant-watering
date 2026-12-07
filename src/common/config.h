/* All tunable paths, rates, and timeouts live here (CLAUDE.md: keep them centralized).
 * Values marked UNMEASURED are design targets from DESIGN.md, not hardware-verified numbers. */
#ifndef PLANT_CONFIG_H
#define PLANT_CONFIG_H

/* Uno serial link. by-id survives re-enumeration (ttyACM0 -> ttyACM1 after an unplug). */
#define CFG_SERIAL_DEV  "/dev/serial/by-id/usb-Arduino__www.arduino.cc__0043_43439343134351905243-if00"
#define CFG_SERIAL_BAUD 9600
#define CFG_LINE_MAX    64          /* bytes; longer lines are discarded */

/* Sampler: exit (code 3) if no valid frame arrives for this long. Uno sends ~1 line / 1.1 s. */
#define CFG_FRAME_TIMEOUT_MS 5000
/* Opening the port resets the Uno (~2 s boot) and the first line is discarded. UNMEASURED. */
#define CFG_FIRST_FRAME_TIMEOUT_MS 10000

/* Storage (mechanism D). DESIGN §4: fsync every 10 s or 50 records. UNMEASURED. */
#define CFG_DATA_DIR_DEFAULT "plant-data"   /* relative to $HOME */
#define CFG_LOG_FILE         "plant.plog"
#define CFG_LOCK_FILE        "LOCK"
#define CFG_SOCK_FILE        "hub.sock"
#define CFG_SYNC_MAX_RECORDS 50
#define CFG_SYNC_MAX_AGE_MS  10000

/* Supervisor (mechanism E). DESIGN §2: backoff 1 s -> 60 s. UNMEASURED. */
#define CFG_HEARTBEAT_PERIOD_MS  1000   /* each daemon writes one status line this often */
#define CFG_HEARTBEAT_TIMEOUT_MS 5000
/* Until a child's FIRST heartbeat (the hub's first one means its log replay is done), the
 * supervisor waits this long instead. 30 s: the container replays 400k records (about 2.5 days
 * of samples) in 0.13 s; a guess of 20x slower on the Pi 3 plus ~10 MB read from SD is about
 * 3 s, so this leaves 10x. UNMEASURED: replace with the time measured on the Pi. */
#define CFG_HEARTBEAT_STARTUP_MS 30000
#define CFG_BACKOFF_MIN_MS       1000
#define CFG_BACKOFF_MAX_MS       60000
#define CFG_STABLE_UPTIME_MS     60000  /* backoff resets after this much uptime */
#define CFG_STATUS_PERIOD_MS     60000  /* soak log: one status line per process this often */
#define CFG_STATUS_LOG_FILE      "plant.log" /* the soak log, in the data dir (text, key=value) */
#define CFG_STOP_GRACE_MS        3000   /* SIGTERM -> SIGKILL */
/* Start order (docs/pumpd.md): the hub starts once pumpd.sock is listening, the sampler once
 * hub.sock is bound. While waiting, the supervisor checks every CFG_START_POLL_MS; after
 * CFG_START_WAIT_MS it logs that the socket isn't ready and keeps waiting. UNMEASURED. */
#define CFG_START_POLL_MS        50
#define CFG_START_WAIT_MS        10000
/* TEST ONLY: `supervisor -t` uses these instead, so restart tests run in seconds. Never for a
 * real run. */
#define CFG_TEST_BACKOFF_MIN_MS   100
#define CFG_TEST_BACKOFF_MAX_MS   1000
#define CFG_TEST_STABLE_UPTIME_MS 3000
#define CFG_TEST_START_WAIT_MS    1000
/* 2x the 1 s heartbeat period, so normal jitter never kills a child in a test; the startup value
 * leaves room for a stand-in that first beats after 3 s (tests/it_supervisor.sh). */
#define CFG_TEST_HEARTBEAT_TIMEOUT_MS 2000
#define CFG_TEST_HEARTBEAT_STARTUP_MS 4000
#define CFG_TEST_STATUS_PERIOD_MS     1000 /* soak log status lines, so a test sees several */

/* plantweb: the read-only status page on the LAN (docs/plantweb.md). */
#define CFG_WEB_PORT 8370
#define CFG_WEB_REFRESH_S 5     /* the page reloads itself this often (a meta tag, no scripts) */
#define CFG_WEB_STALE_MS  10000 /* a sensor reading older than this shows grey and blocks "OK" */
/* A client must send its request AND read the whole reply within this, or it is dropped, so a
 * slow or idle client can't tie up a slot. The page is small and on the LAN. UNMEASURED. */
#define CFG_WEB_CLIENT_TIMEOUT_MS 3000
#define CFG_WEB_REQ_MAX           2048 /* request bytes (line + headers); more: dropped */
#define CFG_WEB_MAX_CLIENTS       16   /* at once; more wait in the listen backlog */
/* Log records read per pass of the loop. A long log (48 h is ~300k records) is caught up over
 * several passes, so the loop keeps serving and beating meanwhile. UNMEASURED on the Pi. */
#define CFG_WEB_READ_CHUNK        20000
/* Process rows come from the end of the soak log (plant.log): this many bytes, about 10 min of
 * status rounds. */
#define CFG_WEB_PROC_TAIL_BYTES   16384

/* Pump safety (CLAUDE.md hard constraint): no single pump run may exceed 10 minutes. Enforced by
 * the pump-control layer and the supervisor; the engine only refuses to ask for more.
 * Never raise without both partners agreeing. Tests may lower it (in their own params). */
#define CFG_PUMP_CAP_MS 600000
/* Pump control turns the pump OFF by itself if it hears nothing from the hub for this long.
 * The hub talks to it at least once a second. UNMEASURED. */
#define CFG_PUMP_HUB_TIMEOUT_MS 5000

/* Watering engine (src/analysis). PLACEHOLDERS, NOT MEASUREMENTS: each value must be replaced
 * from calibration on the real pot, probe and tank before it is trusted.
 * Soil is raw ADC counts; our module reads ~0 dry and rises when wet.
 * Level is the HC-SR04 DISTANCE to the water in mm: larger distance = less water. */
#define CFG_ENG_SOIL_DRY_ENTER      40      /* UNMEASURED placeholder */
#define CFG_ENG_SOIL_DRY_EXIT       80      /* UNMEASURED placeholder */
#define CFG_ENG_SOIL_RAIL_HIGH      1023    /* ADC full scale */
#define CFG_ENG_DRY_DWELL_MS        600000  /* 10 min; UNMEASURED */
#define CFG_ENG_LEVEL_EMPTY_DIST_MM 200     /* UNMEASURED placeholder: depends on the tank */
#define CFG_ENG_LEVEL_FULL_DIST_MM  40      /* UNMEASURED; HC-SR04 is noisy under ~20 mm (DESIGN §5) */
#define CFG_ENG_LEVEL_RESERVE_MM    20      /* UNMEASURED placeholder */
#define CFG_ENG_LEVEL_HYST_MM       10      /* UNMEASURED placeholder */
#define CFG_ENG_LEVEL_CONFIRM       3       /* filtered readings in a row (~3 s) to change state */
#define CFG_ENG_NO_ECHO_RUN         3       /* no-echo readings in a row before LEVEL_NO_ECHO */
#define CFG_ENG_SOIL_RAIL_RUN       5       /* readings in a row at the rail before SOIL_RAIL */
#define CFG_ENG_DOSE_MS             20000   /* UNMEASURED: pump not on the bench yet */
#define CFG_ENG_MIN_INTERVAL_MS     3600000 /* DESIGN §3: at most 1 watering per hour */
#define CFG_ENG_DAILY_DOSE_MS       120000  /* UNMEASURED placeholder */
#define CFG_ENG_START_CONFIRM_MS    3000    /* UNMEASURED: pump control must confirm a start */
#define CFG_ENG_STOP_GRACE_MS       3000    /* UNMEASURED: ...and a stop */
#define CFG_ENG_VERIFY_WINDOW_MS    600000  /* 10 min for the soil to respond; UNMEASURED */
#define CFG_ENG_LEVEL_NOISE_MM      5       /* M3 resting readings varied ~6 mm (16.2-16.8 cm); UNMEASURED */
#define CFG_ENG_LEVEL_DROP_MIN_MM   10      /* UNMEASURED: depends on tank area and dose */
#define CFG_ENG_SOIL_NOISE          10      /* UNMEASURED placeholder */
#define CFG_ENG_SOIL_RISE_MIN       30      /* UNMEASURED placeholder */
#define CFG_ENG_MAX_INCONCLUSIVE    3       /* INCONCLUSIVE results in a row before lockout; placeholder */
/* DESIGN §6 #4: a sensor fault logged in under 5 s, counted from the last good reading. The hub
 * wakes at this deadline (eng_next_deadline_ns), so STALE is logged ~4.5 s after the last reading:
 * 3 missed readings at the Uno's 1 Hz are tolerated (a 4.0 s gap), with 0.5 s of margin to the
 * 5 s limit. 5000 measured 5.88-5.92 s on the Pi
 * (hub woke up to 1 s late). Also the filters' max gap: a longer gap restarts them (E22). */
#define CFG_ENG_STALE_MS            4500
#define CFG_ENG_WARMUP_MS           30000   /* UNMEASURED */

#endif
