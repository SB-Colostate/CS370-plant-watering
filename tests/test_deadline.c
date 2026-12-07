/* eng_next_deadline_ns and the 4.5 s stale threshold (DESIGN §6 #4: a sensor fault logged in under
 * 5 s). Synthetic fixtures, no hardware. The hub sleeps until the engine's next deadline, so:
 *  - each deadline must be exactly when eng_tick would change something (not later: late
 *    detection; not earlier than needed is harmless but wasteful);
 *  - a deadline is always after the engine's current time, so ticking at it never returns the
 *    same (or an older) deadline again: the hub cannot spin on an expired deadline;
 *  - with the default 4500 ms, a sensor that goes quiet is blocked (and the BLOCKS event emitted
 *    for the hub to log) 4.5 s + 1 ns after its last reading;
 *  - 4500 ms is also the filters' max gap: a gap of exactly 4.5 s continues the filter, a longer
 *    one restarts it (and the reservoir must be confirmed again). */
#include <string.h>

#include "analysis/engine.h"
#include "common/config.h"
#include "unit.h"

#define STALE ((uint64_t)CFG_ENG_STALE_MS)

#define SEC 1000000000ull
#define MSEC 1000000ull
#define NONE INT32_MIN
#define NOECHO (-1)

static struct eng E;
static struct eng_out O;
static uint64_t T;

/* Defaults (so stale_ms is the real CFG value), with short timings so tests stay small. */
static struct eng_params test_params(void)
{
    struct eng_params p;
    eng_params_default(&p);
    p.level_empty_dist_mm = 200;
    p.level_full_dist_mm = 40;
    p.warmup_ms = 5000;
    p.dry_dwell_ms = 10000;
    p.dose_ms = 3000;
    p.verify_window_ms = 6000;
    p.min_interval_ms = ENG_DAY_MS / ENG_HISTORY; /* 45 min, the shortest allowed */
    return p;
}

static void start(void)
{
    struct eng_params p = test_params();
    CHECK(eng_init(&E, &p, 0) == 0);
    T = 0;
}

/* Simulated pump control for test_deadlines_always_move_forward: confirms every START at once and
 * ends the dose dose_ms later. Off elsewhere. */
static bool SIM_PUMP, pump_on;
static uint64_t pump_off_at;

static void safe(void)
{
    CHECK(eng_check_output(&E, &O) == NULL);
    CHECK(E.internal_faults == 0 && O.dropped_info == 0 && O.dropped_critical == 0);
    if (SIM_PUMP && O.request == ENG_REQ_START && !pump_on) {
        uint64_t now = E.now_ns;
        eng_on_watering_started(&E, now, &O);
        CHECK(eng_check_output(&E, &O) == NULL);
        pump_on = true;
        pump_off_at = now + (uint64_t)E.p.dose_ms * MSEC;
    }
}

static void sample(int32_t soil, int32_t dist, uint64_t t)
{
    struct record r;
    if (soil != NONE) {
        r = (struct record){.sensor_id = SENSOR_SOIL, .mono_ns = t, .value = soil};
        eng_on_sample(&E, &r, &O);
        safe();
    }
    if (dist != NONE) {
        r = (struct record){.sensor_id = SENSOR_LEVEL, .mono_ns = t};
        if (dist == NOECHO)
            r.flags = REC_F_NO_ECHO;
        else
            r.value = dist;
        eng_on_sample(&E, &r, &O);
        safe();
    }
}

/* One second of Uno output, then a tick at the same time (as test_blocks.c). */
static void step(int32_t soil, int32_t dist)
{
    T += SEC;
    sample(soil, dist, T);
    eng_tick(&E, T, &O);
    safe();
}

static void steps(int n, int32_t soil, int32_t dist)
{
    for (int i = 0; i < n; i++)
        step(soil, dist);
}

static bool blocked(uint32_t bit) { return (eng_blocks(&E) & bit) != 0; }

static int has_blocks_event(uint32_t value)
{
    for (unsigned i = 0; i < O.n_events; i++)
        if (O.ev[i].kind == ENG_EV_BLOCKS && O.ev[i].value == (int32_t)value)
            return 1;
    return 0;
}

static void healthy_start(void)
{
    start();
    steps(12, 300, 100); /* wet soil, 100 mm of water: no watering wanted */
    CHECK(eng_blocks(&E) == 0);
}

/* ---------------------------------------------------------------- the threshold */

static void test_default_stale_is_4500_ms(void)
{
    struct eng_params p;
    eng_params_default(&p);
    CHECK(p.stale_ms == 4500);
    CHECK(CFG_ENG_STALE_MS < 5000); /* DESIGN §6 #4 */
    CHECK(eng_params_check(&p) == NULL);
}

/* ---------------------------------------------------------------- stale on time */

static void test_quiet_sensors_blocked_at_the_deadline(void)
{
    healthy_start();
    uint64_t last = T;
    uint64_t dl = eng_next_deadline_ns(&E);
    CHECK(dl == last + STALE * MSEC + 1); /* nothing else is pending: the sensors are next */

    eng_tick(&E, dl - 1, &O); /* exactly stale_ms old: still fresh */
    safe();
    CHECK(!blocked(ENG_BLK_SOIL_STALE | ENG_BLK_LEVEL_STALE));
    CHECK(eng_next_deadline_ns(&E) == dl);

    eng_tick(&E, dl, &O); /* one ns later: both stale, and the change is handed to the hub to log */
    safe();
    CHECK(blocked(ENG_BLK_SOIL_STALE) && blocked(ENG_BLK_LEVEL_STALE));
    CHECK(has_blocks_event(eng_blocks(&E)));
    CHECK(dl - last < 5000 * MSEC); /* the DESIGN limit, counted from the last reading */
}

static void test_one_sensor_quiet(void)
{
    healthy_start();
    uint64_t soil_last = T;
    steps(2, NONE, 100); /* soil stops, level goes on */
    CHECK(eng_next_deadline_ns(&E) == soil_last + STALE * MSEC + 1);
    steps(1, NONE, 100);
    CHECK(!blocked(ENG_BLK_SOIL_STALE)); /* 3 s */
    eng_tick(&E, soil_last + STALE * MSEC + 1, &O);
    safe();
    CHECK(blocked(ENG_BLK_SOIL_STALE) && !blocked(ENG_BLK_LEVEL_STALE));
    /* Soil is stale now, so its deadline is gone; the level's is next. */
    CHECK(eng_next_deadline_ns(&E) == T + STALE * MSEC + 1);
}

/* ---------------------------------------------------------------- no spinning */

/* Drive the engine the way the hub does: wake at min(next reading, next deadline), tick, repeat.
 * Readings stop for a while, the soil goes dry, a watering runs (pump control simulated here),
 * readings stop again. Every deadline must be after the engine's time, and waking at it must
 * move the deadline on: no deadline is returned twice. */
static void test_deadlines_always_move_forward(void)
{
    start();
    SIM_PUMP = true;
    pump_on = false;
    uint64_t end = 3 * 3600 * SEC, next_reading = SEC, prev_dl = 0;
    long wakes = 0, deadline_wakes = 0, repeats = 0, not_after_now = 0;
    while (T < end) {
        uint64_t dl = eng_next_deadline_ns(&E);
        if (dl != 0 && dl <= E.now_ns) {
            not_after_now++;
            dl = 0; /* counted as a failure; ignore it so the loop still ends */
        }
        if (dl != 0 && dl == prev_dl)
            repeats++; /* the deadline we just woke for (and ticked at) came back */
        prev_dl = 0;
        /* readings: silent 100-130 s and 2000-2010 s */
        bool silent = (next_reading >= 100 * SEC && next_reading < 130 * SEC) ||
                      (next_reading >= 2000 * SEC && next_reading < 2010 * SEC);
        uint64_t t = next_reading;
        if (dl != 0 && dl < t)
            t = dl;
        if (pump_on && pump_off_at < t)
            t = pump_off_at;
        T = t;
        wakes++;
        if (pump_on && T == pump_off_at) {
            pump_on = false;
            eng_on_watering_stopped(&E, T, E.p.dose_ms, ENG_STOP_DOSE_DONE, &O);
            safe();
        } else if (T == next_reading) {
            next_reading += SEC;
            if (!silent) {
                /* dry after 200 s; wet again 5 s after the pump started */
                bool wet = T < 200 * SEC || (E.started_ns && T > E.started_ns + 5 * SEC);
                sample(wet ? 300 : 20, E.started_ns ? 120 : 100, T); /* 20 mm used */
            }
        } else {
            deadline_wakes++;
            prev_dl = dl;
        }
        eng_tick(&E, T, &O);
        safe();
    }
    SIM_PUMP = false;
    CHECK(not_after_now == 0);
    CHECK(repeats == 0);
    CHECK(E.started_ns != 0); /* the run really watered... */
    CHECK(eng_last_diag(&E) == ENG_DIAG_OK && eng_phase(&E) != ENG_LOCKOUT); /* ...and it went well */
    /* Readings arrive 1/s for ~3 h; deadline wake-ups are few on top of that. */
    printf("    %ld wakes, %ld of them for a deadline; last phase %s, lock %s\n", wakes, deadline_wakes,
           eng_phase_name(eng_phase(&E)), eng_lock_name(eng_lock_reason(&E)));
    CHECK(deadline_wakes < 50);
}

/* A deadline that passes without changing anything (the dwell ending while blocked) must not
 * be returned again; otherwise the hub would wake for it over and over. */
static void test_passed_dwell_while_blocked_not_returned(void)
{
    start();
    steps(12, 300, 195); /* healthy soil, but 5 mm of water: RESERVOIR_LOW */
    CHECK(blocked(ENG_BLK_RESERVOIR_LOW));
    steps(40, 20, 195);  /* dry: DRY_DWELL, the 10 s dwell ends, still blocked */
    CHECK(eng_phase(&E) == ENG_DRY_DWELL && eng_needs_water(&E));
    uint64_t dl = eng_next_deadline_ns(&E);
    CHECK(dl > E.now_ns);
    CHECK(dl == T + STALE * MSEC + 1); /* only the sensors' staleness is still ahead */
}

static void test_nothing_pending(void)
{
    start();
    CHECK(eng_next_deadline_ns(&E) == 0); /* no data yet: no filter ready, no warm-up started */
    struct eng_params p = test_params();
    p.stale_ms = 0; /* invalid */
    CHECK(eng_init(&E, &p, 0) != 0);
    CHECK(eng_next_deadline_ns(&E) == 0);
}

/* ---------------------------------------------------------------- each kind of deadline */

/* White-box: no sensor data (so no stale deadline), one phase set up by hand. */
static void bare(uint64_t now)
{
    start();
    E.now_ns = now;
}

static void test_phase_deadlines(void)
{
    bare(100 * SEC);
    E.phase = ENG_DRY_DWELL;
    E.dry_since_ns = 95 * SEC;
    CHECK(eng_next_deadline_ns(&E) == 105 * SEC); /* needs_water at elapsed >= dwell */

    bare(100 * SEC);
    E.phase = ENG_START_REQUESTED;
    E.requested_ns = 99 * SEC;
    CHECK(eng_next_deadline_ns(&E) == 99 * SEC + (uint64_t)E.p.start_confirm_ms * MSEC + 1);

    bare(100 * SEC);
    E.phase = ENG_WATERING;
    E.started_ns = 99 * SEC; /* dose 3 s + grace 3 s, lockout only when exceeded */
    CHECK(eng_next_deadline_ns(&E) == 105 * SEC + 1);
    E.stop_requested = true;
    E.stop_requested_ns = 100 * SEC; /* grace 3 s */
    CHECK(eng_next_deadline_ns(&E) == 103 * SEC + 1);

    bare(100 * SEC);
    E.phase = ENG_VERIFYING;
    E.verify_start_ns = 98 * SEC; /* window 6 s */
    CHECK(eng_next_deadline_ns(&E) == 104 * SEC);

    bare(100 * SEC);
    E.phase = ENG_LOCKOUT;
    CHECK(eng_next_deadline_ns(&E) == 0);
}

static void test_limit_and_warmup_deadlines(void)
{
    bare(100 * SEC);
    E.hist[0] = (struct eng_start){.t_ns = 90 * SEC, .dose_ms = 3000};
    E.n_hist = 1;
    CHECK(eng_next_deadline_ns(&E) == 90 * SEC + (uint64_t)E.p.min_interval_ms * MSEC);

    bare(4000 * SEC); /* past the rate limit: the start leaves the 24 h window next */
    E.hist[0] = (struct eng_start){.t_ns = 90 * SEC, .dose_ms = 3000};
    E.n_hist = 1;
    CHECK(eng_next_deadline_ns(&E) == 90 * SEC + (uint64_t)ENG_DAY_MS * MSEC);

    bare(100 * SEC); /* a start from before this boot (negative time) */
    E.hist[0] = (struct eng_start){.t_ns = -(int64_t)(10 * SEC), .dose_ms = 3000};
    E.n_hist = 1;
    CHECK(eng_next_deadline_ns(&E) == (uint64_t)E.p.min_interval_ms * MSEC - 10 * SEC);

    bare(100 * SEC);
    E.capped_until_ns = 200 * SEC;
    CHECK(eng_next_deadline_ns(&E) == 200 * SEC);

    bare(100 * SEC);
    E.warm_started = true;
    E.warm_start_ns = 98 * SEC; /* warm-up 5 s */
    CHECK(eng_next_deadline_ns(&E) == 103 * SEC);
}

/* ---------------------------------------------------------------- filters at the stale_ms gap */

static void test_gap_of_exactly_stale_ms_continues(void)
{
    healthy_start();
    T += STALE * MSEC; /* readings exactly stale_ms apart: still continuous */
    sample(300, 100, T);
    eng_tick(&E, T, &O);
    safe();
    CHECK(E.soil.resets == 0 && E.level.resets == 0);
    CHECK(eng_blocks(&E) == 0); /* never went stale, reservoir still OK */
}

static void test_gap_over_stale_ms_restarts_filters(void)
{
    healthy_start();
    T += STALE * MSEC + 1 * MSEC; /* 1 ms more than the max gap */
    eng_tick(&E, T, &O);
    safe();
    CHECK(blocked(ENG_BLK_SOIL_STALE) && blocked(ENG_BLK_LEVEL_STALE));
    sample(300, 100, T);
    eng_tick(&E, T, &O);
    safe();
    CHECK(E.soil.resets == 1 && E.level.resets == 1);
    /* Old readings are dropped: soil needs 5 new ones, the level 3, then 3 to confirm OK. */
    CHECK(blocked(ENG_BLK_SOIL_STALE) && blocked(ENG_BLK_LEVEL_STALE));
    CHECK(eng_reservoir(&E) == ENG_RES_UNKNOWN);
    steps(4, 300, 100);
    CHECK(!blocked(ENG_BLK_SOIL_STALE | ENG_BLK_LEVEL_STALE));
    CHECK(eng_reservoir(&E) == ENG_RES_OK && eng_blocks(&E) == 0); /* warm-up is not repeated */
}

static void test_no_echo_for_over_4_s_goes_stale(void)
{
    healthy_start();
    steps(4, 300, NOECHO); /* no-echo readings carry no distance: the level's age grows */
    CHECK(blocked(ENG_BLK_LEVEL_NO_ECHO) && !blocked(ENG_BLK_LEVEL_STALE));
    step(300, NOECHO); /* 5 s since the last echo */
    CHECK(blocked(ENG_BLK_LEVEL_STALE));
    step(300, 100);    /* echo back after a 6 s gap: the level filter restarts */
    CHECK(E.level.resets == 1 && eng_reservoir(&E) == ENG_RES_UNKNOWN);
    steps(4, 300, 100);
    CHECK(eng_blocks(&E) == 0);
}

int main(void)
{
    RUN(test_default_stale_is_4500_ms);
    RUN(test_quiet_sensors_blocked_at_the_deadline);
    RUN(test_one_sensor_quiet);
    RUN(test_deadlines_always_move_forward);
    RUN(test_passed_dwell_while_blocked_not_returned);
    RUN(test_nothing_pending);
    RUN(test_phase_deadlines);
    RUN(test_limit_and_warmup_deadlines);
    RUN(test_gap_of_exactly_stale_ms_continues);
    RUN(test_gap_over_stale_ms_restarts_filters);
    RUN(test_no_echo_for_over_4_s_goes_stale);
    return unit_done("test_deadline");
}
