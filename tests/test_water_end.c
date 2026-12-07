/* WATER_END (the runtime pumpd measured) and PUMP_UNAVAILABLE, in the engine. Synthetic, no I/O.
 *  - Restore: a watering counts max(dose, ran) against the daily cap; a missing, smaller, late or
 *    corrupt WATER_END can only leave the count as it was or make it larger (never frees capacity);
 *    WATER_END closes nothing (an intent with only a WATER_END is still UNFINISHED_WATERING) and
 *    clears nothing (a lockout stays; it even breaks an ACK/ACK_SAVED pair placed around it).
 *  - Live: eng_on_watering_stopped with ran > dose raises that watering's count the same way.
 *  - PUMP_UNAVAILABLE: blocks a start, is not a safety block (a running dose is not stopped by it),
 *    and clears when pumpd is back. */
#include <string.h>

#include "analysis/engine.h"
#include "unit.h"

#define SEC 1000000000ull
#define MSEC 1000000ull

static struct eng E;
static struct eng_out O;
static uint64_t T;

static struct eng_params test_params(void)
{
    struct eng_params p;
    eng_params_default(&p);
    p.level_empty_dist_mm = 200;
    p.level_full_dist_mm = 40;
    p.warmup_ms = 5000;
    p.dry_dwell_ms = 3000;
    p.dose_ms = 3000;
    p.verify_window_ms = 6000;
    p.min_interval_ms = ENG_DAY_MS / ENG_HISTORY;
    return p;
}

static void start(void)
{
    struct eng_params p = test_params();
    CHECK(eng_init(&E, &p, 0) == 0);
    T = 0;
}

static uint32_t counted(void) /* total counted against the daily cap */
{
    uint32_t n = 0;
    for (unsigned i = 0; i < E.n_hist; i++)
        n += E.hist[i].dose_ms;
    return n;
}

#define END(ran, why) ENG_WATER_END_VALUE((uint32_t)(ran), (why))

static void restore(enum eng_event_kind k, int32_t v)
{
    T += SEC;
    eng_restore_event(&E, k, v, T);
}

static void restore_done(void)
{
    T += SEC;
    E.now_ns = T;
    eng_restore_done(&E, &O);
    CHECK(eng_check_output(&E, &O) == NULL);
}

/* ---------------------------------------------------------------- the record value */

static void test_value_encoding(void)
{
    CHECK(ENG_WATER_END_RAN_MS(END(3012, 1)) == 3012 && ENG_WATER_END_WHY(END(3012, 1)) == 1);
    CHECK(ENG_WATER_END_RAN_MS(END(600000, 4)) == 600000 && ENG_WATER_END_WHY(END(600000, 4)) == 4);
    CHECK(ENG_WATER_END_RAN_MS(END(0xFFFFFFFFu, 7)) == ENG_WATER_END_MS_MAX); /* saturates */
}

/* ---------------------------------------------------------------- restore */

static void test_restore_counts_the_longer_runtime(void)
{
    start();
    restore(ENG_EV_WATER_INTENT, 3000);
    restore(ENG_EV_WATER_END, END(4200, 1));
    restore(ENG_EV_DIAG, ENG_DIAG_OK);
    restore_done();
    CHECK(E.n_hist == 1 && counted() == 4200);
    CHECK(eng_phase(&E) != ENG_LOCKOUT);
}

static void test_restore_shorter_runtime_keeps_the_dose(void)
{
    start();
    restore(ENG_EV_WATER_INTENT, 3000);
    restore(ENG_EV_WATER_END, END(1200, 2)); /* stopped early: still counts the full dose */
    restore(ENG_EV_DIAG, ENG_DIAG_INCONCLUSIVE);
    restore_done();
    CHECK(counted() == 3000);
}

static void test_restore_missing_end_counts_the_dose(void)
{
    start();
    restore(ENG_EV_WATER_INTENT, 3000);
    restore(ENG_EV_DIAG, ENG_DIAG_OK);
    restore_done();
    CHECK(counted() == 3000);
}

static void test_restore_corrupt_end_counts_the_cap(void)
{
    start();
    restore(ENG_EV_WATER_INTENT, 3000);
    restore(ENG_EV_WATER_END, (int32_t)0xFFFFFFFF); /* unreadable runtime: assume the worst */
    restore(ENG_EV_DIAG, ENG_DIAG_OK);
    restore_done();
    CHECK(counted() == E.p.pump_cap_ms);
}

static void test_restore_end_after_close_is_ignored(void)
{
    start();
    restore(ENG_EV_WATER_INTENT, 3000);
    restore(ENG_EV_DIAG, ENG_DIAG_OK);
    restore(ENG_EV_WATER_END, END(9000, 1)); /* belongs to no open intent */
    restore_done();
    CHECK(counted() == 3000);
}

static void test_restore_end_applies_to_its_own_intent_only(void)
{
    start();
    restore(ENG_EV_WATER_INTENT, 3000);
    restore(ENG_EV_DIAG, ENG_DIAG_OK);
    restore(ENG_EV_WATER_INTENT, 3000);
    restore(ENG_EV_WATER_END, END(5000, 1));
    restore(ENG_EV_DIAG, ENG_DIAG_OK);
    restore_done();
    CHECK(E.n_hist == 2 && E.hist[0].dose_ms == 3000 && E.hist[1].dose_ms == 5000);
}

static void test_restore_end_does_not_close_an_intent(void)
{
    start();
    restore(ENG_EV_WATER_INTENT, 3000);
    restore(ENG_EV_WATER_END, END(3000, 1)); /* pumpd finished, but no DIAG/LOCKOUT was logged */
    restore_done();
    CHECK(eng_phase(&E) == ENG_LOCKOUT && eng_lock_reason(&E) == ENG_LOCK_UNFINISHED_WATERING);
}

static void test_restore_end_does_not_clear_a_lockout(void)
{
    start();
    restore(ENG_EV_WATER_INTENT, 3000);
    restore(ENG_EV_WATER_END, END(3000, 4)); /* HUB_SILENT */
    restore(ENG_EV_LOCKOUT, ENG_LOCK_ACTUATOR);
    restore(ENG_EV_WATER_END, END(0, 2));
    restore_done();
    CHECK(eng_phase(&E) == ENG_LOCKOUT && eng_lock_reason(&E) == ENG_LOCK_ACTUATOR);

    /* An ACK + ACK_SAVED pair split by a WATER_END clears nothing (the pair must be adjacent). */
    start();
    restore(ENG_EV_LOCKOUT, ENG_LOCK_ACTUATOR);
    restore(ENG_EV_ACK, ENG_LOCK_ACTUATOR);
    restore(ENG_EV_WATER_END, END(0, 2));
    restore(ENG_EV_ACK_SAVED, ENG_LOCK_ACTUATOR);
    restore_done();
    CHECK(eng_phase(&E) == ENG_LOCKOUT);
}

/* ---------------------------------------------------------------- live */

static void sample(int32_t soil, int32_t dist)
{
    struct record r = {.sensor_id = SENSOR_SOIL, .mono_ns = T, .value = soil};
    eng_on_sample(&E, &r, &O);
    CHECK(eng_check_output(&E, &O) == NULL);
    r = (struct record){.sensor_id = SENSOR_LEVEL, .mono_ns = T, .value = dist};
    eng_on_sample(&E, &r, &O);
    CHECK(eng_check_output(&E, &O) == NULL);
}

/* One second of readings and a tick; returns whether a START was requested in it. */
static bool step(int32_t soil, int32_t dist)
{
    T += SEC;
    sample(soil, dist);
    bool started = O.request == ENG_REQ_START;
    eng_tick(&E, T, &O);
    CHECK(eng_check_output(&E, &O) == NULL);
    return started || O.request == ENG_REQ_START;
}

/* Healthy and dry until the engine asks for water; returns after the START (or n steps). */
static bool until_start(int n)
{
    for (int i = 0; i < n; i++)
        if (step(20, 100))
            return true;
    return false;
}

static void test_live_stop_raises_the_count(void)
{
    start();
    restore_done();
    CHECK(until_start(30));
    CHECK(eng_phase(&E) == ENG_START_REQUESTED && counted() == 3000);
    eng_on_watering_started(&E, T, &O);
    T += 3 * SEC;
    eng_on_watering_stopped(&E, T, 3400, ENG_STOP_DOSE_DONE, &O); /* ran 400 ms over (within grace) */
    CHECK(eng_check_output(&E, &O) == NULL);
    CHECK(eng_phase(&E) == ENG_VERIFYING);
    CHECK(counted() == 3400);
}

static void test_live_short_stop_keeps_the_dose(void)
{
    start();
    restore_done();
    CHECK(until_start(30));
    eng_on_watering_started(&E, T, &O);
    T += SEC;
    eng_on_watering_stopped(&E, T, 900, ENG_STOP_ACT_FAIL, &O); /* link lost: lower bound only */
    CHECK(eng_phase(&E) == ENG_LOCKOUT && eng_lock_reason(&E) == ENG_LOCK_ACTUATOR);
    CHECK(counted() == 3000);
}

/* ---------------------------------------------------------------- PUMP_UNAVAILABLE */

static void test_unavailable_blocks_a_start(void)
{
    start();
    eng_set_pump_available(&E, false);
    restore_done();
    CHECK(!until_start(30)); /* dry for long enough, everything else fine: still no START */
    CHECK(eng_blocks(&E) == ENG_BLK_PUMP_UNAVAILABLE);
    CHECK(eng_needs_water(&E));
    eng_set_pump_available(&E, true);
    CHECK(step(20, 100)); /* the next input clears the block and asks */
    CHECK(eng_phase(&E) == ENG_START_REQUESTED);
}

static void test_unavailable_is_not_a_safety_block(void)
{
    CHECK((ENG_BLK_SAFETY & ENG_BLK_PUMP_UNAVAILABLE) == 0);
    start();
    restore_done();
    CHECK(until_start(30));
    eng_on_watering_started(&E, T, &O);
    eng_set_pump_available(&E, false); /* the hub reports a dropped run separately (ACT_FAIL) */
    step(20, 100);
    CHECK(eng_phase(&E) == ENG_WATERING && O.request != ENG_REQ_STOP);
    CHECK(eng_blocks(&E) & ENG_BLK_PUMP_UNAVAILABLE);
    CHECK(strcmp(eng_block_name(ENG_BLK_PUMP_UNAVAILABLE), "PUMP_UNAVAILABLE") == 0);
}

int main(void)
{
    RUN(test_value_encoding);
    RUN(test_restore_counts_the_longer_runtime);
    RUN(test_restore_shorter_runtime_keeps_the_dose);
    RUN(test_restore_missing_end_counts_the_dose);
    RUN(test_restore_corrupt_end_counts_the_cap);
    RUN(test_restore_end_after_close_is_ignored);
    RUN(test_restore_end_applies_to_its_own_intent_only);
    RUN(test_restore_end_does_not_close_an_intent);
    RUN(test_restore_end_does_not_clear_a_lockout);
    RUN(test_live_stop_raises_the_count);
    RUN(test_live_short_stop_keeps_the_dose);
    RUN(test_unavailable_blocks_a_start);
    RUN(test_unavailable_is_not_a_safety_block);
    return unit_done("test_water_end");
}
