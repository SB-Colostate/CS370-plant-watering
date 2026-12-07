/* plantweb's view of the data dir (docs/plantweb.md). READ-ONLY: it opens plant.plog read-only
 * and never writes anything.
 *
 * Read incrementally: plantctl status replays the whole log on every call, which on a 48 h log
 * on the Pi could take long enough to stall the page and its heartbeat. plantweb keeps the log
 * open and reads only the records added since it last looked, at most `max` per call, so a long
 * log is caught up over several passes of the loop. Each record goes through the hub's own
 * restart replay (eng_restore_event, as plantctl does), and the page finishes it on a copy
 * (webstate_engine), so the state shown is the one a restarted hub would resume. */
#ifndef PLANT_WEBSTATE_H
#define PLANT_WEBSTATE_H

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#include "analysis/engine.h"
#include "store/record.h"

struct webstate {
    char dir[PATH_MAX];
    int fd;           /* plant.plog, read-only; -1: not open (no log yet) */
    dev_t dev;        /* which file fd is: a new file under the same name starts over */
    ino_t ino;
    uint32_t next;    /* records read so far; the next one has seq == next */
    uint32_t total;   /* whole records in the file at the last look */
    bool stuck;       /* record `next` is not valid (yet): a torn tail, or being written */
    bool eng_ok;      /* eng_init accepted the params; if not, the engine state is unknown */
    struct eng e;     /* the restart replay over every record read so far */
    /* Latest records of each kind. Phase and blocks only since the last START: they are logged
     * only on change and are not durable, so older ones belong to an earlier hub run. */
    struct record soil, level, phase, blocks, lock;
    bool have_soil, have_level, have_phase, have_blocks, have_lock;
    /* The last watering: its WATER_INTENT, and the DIAG or LOCKOUT that closed it. */
    struct record intent, result;
    bool have_intent, have_result;
};

/* The engine state, finished from the replay (the same rules as plantctl status). */
struct web_engine {
    bool unknown;     /* engine params invalid: nothing is known */
    bool locked;      /* in LOCKOUT, for `why` */
    bool derived;     /* the replay found a lockout that has no LOCKOUT record yet */
    bool in_progress; /* an intent without a result while a hub runs: watering right now */
    enum eng_lock why;
};

void webstate_init(struct webstate *ws, const char *dir);
/* Reads at most max new records. Opens the log if it wasn't there before, and starts over if the
 * file was replaced or got shorter. Never fails: a log it can't read just shows as missing. */
void webstate_read(struct webstate *ws, uint32_t max);
/* Every whole record in the file has been read (or the next one is not valid yet). */
bool webstate_caught_up(const struct webstate *ws);
/* hub: store_locked() of the data dir (1: a hub is running). */
void webstate_engine(const struct webstate *ws, int hub, struct web_engine *out);
void webstate_close(struct webstate *ws);

/* One process, from the soak log (DIR/plant.log, written by the supervisor; EVALUATION.md §2). */
struct web_proc {
    const char *name;
    bool seen;           /* has a line in the part of plant.log read (since its last kind=start) */
    bool running;
    long long line_ms;   /* mono_ms of its latest line (the supervisor's CLOCK_MONOTONIC) */
    long long up_s;      /* uptime at that line */
    unsigned restarts;
    char how[32];        /* how it last exited, e.g. "signal:9" ("" if it hasn't) */
    bool restarting;     /* exited, and a restart is pending */
};
#define WEB_NPROCS 4 /* pumpd, hub, sampler, plantweb */

/* Fills procs from the last CFG_WEB_PROC_TAIL_BYTES of DIR/plant.log. Returns false if there is
 * no plant.log (not started by the supervisor). */
bool web_procs_read(const char *dir, struct web_proc procs[WEB_NPROCS]);

/* CLOCK_MONOTONIC now, in ns: the clock records are stamped with. */
uint64_t web_mono_ns(void);

#endif
