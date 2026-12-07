/* Hub glue: hub + store <-> watering engine <-> pumpd. See water.h. */
#include "hub/water.h"

#include <stdio.h>
#include <time.h>
#include <unistd.h>

#include "actuator/pump.h" /* enum pump_end, pump_end_name: the codes pumpd reports */
#include "common/exitcodes.h"

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* Engine event kind <-> log record kind (record.h). */
static unsigned rec_kind(enum eng_event_kind k)
{
    switch (k) {
    case ENG_EV_WATER_INTENT: return REC_EV_WATER_INTENT;
    case ENG_EV_DIAG: return REC_EV_DIAG;
    case ENG_EV_LOCKOUT: return REC_EV_LOCKOUT;
    case ENG_EV_ACK: return REC_EV_ACK;
    case ENG_EV_PHASE: return REC_EV_PHASE;
    case ENG_EV_BLOCKS: return REC_EV_BLOCKS;
    case ENG_EV_ACK_SAVED: return REC_EV_ACK_SAVED;
    case ENG_EV_WATER_END: return REC_EV_WATER_END; /* never emitted by the engine */
    case ENG_EV_NONE: break;
    }
    return 0;
}

static enum eng_event_kind eng_kind(const struct record *r)
{
    if (!(r->flags & REC_F_EVENT) || r->sensor_id != SENSOR_SYSTEM)
        return ENG_EV_NONE;
    switch (REC_EVENT_KIND(r->flags)) {
    case REC_EV_WATER_INTENT: return ENG_EV_WATER_INTENT;
    case REC_EV_DIAG: return ENG_EV_DIAG;
    case REC_EV_LOCKOUT: return ENG_EV_LOCKOUT;
    case REC_EV_ACK: return ENG_EV_ACK;
    case REC_EV_PHASE: return ENG_EV_PHASE;
    case REC_EV_BLOCKS: return ENG_EV_BLOCKS;
    case REC_EV_ACK_SAVED: return ENG_EV_ACK_SAVED;
    case REC_EV_WATER_END: return ENG_EV_WATER_END;
    default: return ENG_EV_NONE; /* samples, START, GAP...: only the time is used */
    }
}

/* pumpd's reason -> the engine's: anything abnormal (HUB_SILENT, REFUSED, SWITCH_FAILED,
 * SHUTDOWN, unknown) is an actuator failure. */
static enum eng_stop eng_stop_of(unsigned why)
{
    switch (why) {
    case PUMP_END_DOSE_DONE: return ENG_STOP_DOSE_DONE;
    case PUMP_END_STOPPED: return ENG_STOP_REQUESTED;
    case PUMP_END_CAP: return ENG_STOP_CAP;
    default: return ENG_STOP_ACT_FAIL;
    }
}

static int append(struct water *w, unsigned kind, int32_t value, bool durable)
{
    struct record r = {
        .sensor_id = SENSOR_SYSTEM,
        .flags = REC_EVENT_FLAGS(kind),
        .mono_ns = mono_ns(),
        .wall_s = (int64_t)time(NULL),
        .value = value,
    };
    return store_append(w->s, &r, durable ? STORE_DURABLE : 0);
}

/* Every engine output: save its events first (durable ones with fdatasync), and only then pass
 * its request to pumpd. If a save fails, return the error WITHOUT acting on the request: the hub
 * exits, its link to pumpd drops, and pumpd stops the pump. */
static int from_engine(struct water *w, const struct eng_out *out)
{
    for (unsigned i = 0; i < out->n_events; i++) {
        int rc = append(w, rec_kind(out->ev[i].kind), out->ev[i].value, out->ev[i].durable);
        if (rc != 0) {
            fprintf(stderr, "water: could not save engine event kind %u: request not passed on\n",
                    rec_kind(out->ev[i].kind));
            return rc;
        }
        w->events_logged++;
    }
    if (out->dropped_info || out->dropped_critical)
        fprintf(stderr, "water: ERROR engine dropped events (info=%u critical=%u)\n", out->dropped_info,
                out->dropped_critical);

    if (out->request == ENG_REQ_START) {
        if (pumplink_start(&w->link, mono_ns(), out->dose_ms) == 0)
            return 0; /* STARTED or STOPPED (or the link dropping) will tell the engine */
        /* Cannot happen: ENG_BLK_PUMP_UNAVAILABLE blocks a start while the link is down, and the
         * engine never asks for a second run. Treat it as the actuator failing. */
        fprintf(stderr, "water: START not sent to pumpd (link %s): actuator failure\n",
                pumplink_up(&w->link) ? "up, run already open" : "down");
        struct eng_out o2;
        eng_on_watering_stopped(&w->e, mono_ns(), 0, ENG_STOP_ACT_FAIL, &o2);
        return from_engine(w, &o2);
    }
    if (out->request == ENG_REQ_STOP)
        pumplink_stop(&w->link, mono_ns());
    return 0;
}

/* One report from the pumpd link. */
static int from_link(struct water *w, const struct pl_report *rep)
{
    struct eng_out out;
    switch (rep->kind) {
    case PL_UP:
        if (rep->state == PUMP_FAULT)
            fprintf(stderr, "water: pumpd reports its pump in FAULT (OFF not confirmed): no watering\n");
        eng_set_pump_available(&w->e, rep->state != PUMP_FAULT);
        return 0;
    case PL_DOWN:
        eng_set_pump_available(&w->e, false);
        if (!rep->run_open)
            return 0;
        /* B2: we can't know whether pumpd switched OFF (it does on a drop) or died with the relay
         * on. No WATER_END: the cap counts the dose (the time since STARTED is a lower bound). */
        eng_on_watering_stopped(&w->e, mono_ns(), rep->ran_ms, ENG_STOP_ACT_FAIL, &out);
        return from_engine(w, &out);
    case PL_STARTED:
        eng_on_watering_started(&w->e, mono_ns(), &out);
        return from_engine(w, &out);
    case PL_STOPPED: {
        if (rep->state == PUMP_FAULT)
            eng_set_pump_available(&w->e, false);
        /* What pumpd measured, on disk before the engine acts on it. If this save fails the hub
         * exits with the intent still open: UNFINISHED_WATERING after a restart. */
        int rc = append(w, REC_EV_WATER_END, ENG_WATER_END_VALUE(rep->ran_ms, rep->why), true);
        if (rc != 0) {
            fprintf(stderr, "water: WATER_END not saved: engine not told\n");
            return rc;
        }
        w->water_ends++;
        fprintf(stderr, "water: pumpd: run ended (%s) after %u ms%s\n", pump_end_name((enum pump_end)rep->why),
                rep->ran_ms, rep->unexpected ? " (NOT requested)" : "");
        eng_on_watering_stopped(&w->e, mono_ns(), rep->ran_ms, eng_stop_of(rep->why), &out);
        return from_engine(w, &out);
    }
    case PL_NONE:
        break;
    }
    return 0;
}

void water_init(struct water *w, const char *dir)
{
    pumplink_init(&w->link, dir, (uint32_t)getpid());
}

int water_open(struct water *w, struct store *s, const char *dir, bool test_timings)
{
    w->s = s;
    struct eng_params p;
    eng_params_default(&p);
    if (test_timings) {
        /* Short timings so a whole cycle runs in seconds. TEST ONLY. */
        p.dry_dwell_ms = 3000;
        p.warmup_ms = 3000;
        p.dose_ms = 3000;
        p.verify_window_ms = 6000;
        fprintf(stderr, "water: TEST TIMINGS (-t): dwell 3 s, warm-up 3 s, dose 3 s, verify 6 s\n");
    }
    if (eng_init(&w->e, &p, mono_ns()) != 0) {
        fprintf(stderr, "water: engine params invalid: %s\n", eng_params_check(&p));
        return EXIT_USAGE;
    }
    eng_set_pump_available(&w->e, false); /* until pumpd says WELCOME */

    /* Replay the WHOLE log, oldest first (docs/engine-hub-integration.md §2). */
    struct store_reader rd;
    int rc = store_reader_open(&rd, dir);
    if (rc != 0)
        return rc;
    for (uint32_t i = 0; i < rd.count && rc == 0; i++) {
        struct record r;
        rc = store_reader_get(&rd, i, &r);
        if (rc == 0) {
            enum eng_event_kind k = eng_kind(&r);
            eng_restore_event(&w->e, k, k == ENG_EV_NONE ? 0 : r.value, r.mono_ns);
            w->replayed++;
        }
    }
    store_reader_close(&rd);
    if (rc != 0) {
        fprintf(stderr, "water: replay failed at a record (rc=%d)\n", rc);
        return rc;
    }

    struct eng_out out;
    eng_restore_done(&w->e, &out);
    w->engine_ready = true;
    fprintf(stderr, "water: replayed %lu records; engine %s (lock %s)\n", w->replayed,
            eng_phase_name(eng_phase(&w->e)), eng_lock_name(eng_lock_reason(&w->e)));
    return from_engine(w, &out);
}

int water_on_sample(struct water *w, const struct record *r)
{
    struct eng_out out;
    eng_on_sample(&w->e, r, &out);
    return from_engine(w, &out);
}

int water_tick(struct water *w)
{
    struct pl_report rep;
    while (pumplink_next(&w->link, mono_ns(), &rep) == 1) {
        int rc = from_link(w, &rep);
        if (rc != 0)
            return rc;
    }
    struct eng_out out;
    eng_tick(&w->e, mono_ns(), &out);
    return from_engine(w, &out);
}

int water_pump_fd(const struct water *w)
{
    return pumplink_fd(&w->link);
}

int water_wake_ms(const struct water *w)
{
    uint64_t now = mono_ns();
    int link = pumplink_due_ms(&w->link, now);
    if (!w->engine_ready)
        return link;
    uint64_t dl = eng_next_deadline_ns(&w->e);
    if (dl == 0)
        return link;
    if (dl <= now)
        return 0; /* passed since the last tick: one immediate pass, then eng_tick moves it on */
    uint64_t ms = (dl - now + 999999u) / 1000000u; /* round UP: wake at or just after it */
    int eng = ms > 3600000u ? 3600000 : (int)ms;
    return link >= 0 && link < eng ? link : eng;
}

int water_close(struct water *w)
{
    uint32_t ran_ms;
    bool open = pumplink_close(&w->link, mono_ns(), &ran_ms);
    if (!open || !w->engine_ready || !w->s)
        return 0;
    /* A run was open: pumpd stops it as the link drops. As for any lost run, the engine records
     * an actuator failure (an ACTUATOR lockout a person acknowledges), as before with SHUTDOWN. */
    struct eng_out out;
    eng_on_watering_stopped(&w->e, mono_ns(), ran_ms, ENG_STOP_ACT_FAIL, &out);
    return from_engine(w, &out);
}

/* Saves out's events (from_engine) after checking that it holds the durable event `kind`.
 * Returns 0, the save error, or -1 if the event was missing (nothing to save: stay locked out). */
static int save_ack_step(struct water *w, const struct eng_out *out, enum eng_event_kind kind,
                         enum eng_lock reason)
{
    const char *name = kind == ENG_EV_ACK ? "ACK" : "ACK_SAVED";
    int has = 0;
    for (unsigned i = 0; i < out->n_events; i++)
        if (out->ev[i].kind == kind && out->ev[i].durable)
            has = 1;
    int rc = from_engine(w, out);
    if (rc != 0) {
        fprintf(stderr, "water: %s of %s not saved: still locked out\n", name, eng_lock_name(reason));
        return rc;
    }
    if (!has) { /* never expected: the engine emits it whenever the step applies */
        fprintf(stderr, "water: engine emitted no %s for %s: still locked out\n", name, eng_lock_name(reason));
        return -1;
    }
    return 0;
}

int water_ack(struct water *w, enum eng_lock reason)
{
    enum eng_phase ph = w->engine_ready ? eng_phase(&w->e) : ENG_IDLE;
    enum eng_lock cur = w->engine_ready ? eng_lock_reason(&w->e) : ENG_LOCK_NONE;
    if (ph != ENG_LOCKOUT || cur != reason) {
        fprintf(stderr, "water: ACK of %s ignored: engine %s, lock %s\n", eng_lock_name(reason),
                w->engine_ready ? eng_phase_name(ph) : "not started", eng_lock_name(cur));
        return 0;
    }

    /* from_engine appends each event with its durability (STORE_DURABLE: write + fdatasync) and
     * returns nonzero, without acting on the request, as soon as one save fails. Each step below
     * runs only if the previous record was saved; until step 3 the engine stays locked out. */
    struct eng_out out;
    eng_acknowledge(&w->e, mono_ns(), &out); /* 1: the ACK */
    int rc = save_ack_step(w, &out, ENG_EV_ACK, reason);
    if (rc != 0)
        return rc < 0 ? 0 : rc;
    eng_ack_saved(&w->e, mono_ns(), &out); /* 2: the ACK is on disk; save ACK_SAVED, the proof */
    rc = save_ack_step(w, &out, ENG_EV_ACK_SAVED, reason);
    if (rc != 0)
        return rc < 0 ? 0 : rc;
    eng_ack_committed(&w->e, mono_ns(), &out); /* 3: ACK_SAVED is on disk: clear the fault */
    fprintf(stderr, "water: lockout %s acknowledged (ACK and ACK_SAVED saved)\n", eng_lock_name(reason));
    return from_engine(w, &out);
}
