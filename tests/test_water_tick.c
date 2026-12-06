/* Regression: a START that comes out of water_tick() (the dwell expires between two samples)
 * must give the full dose, exactly as a START that comes out of water_on_sample() does.
 * Found on the Pi on 2026-12-06 (scenario (a), simulated sensors and SIMULATED relay): a
 * tick-driven start was switched OFF ~2 ms after ON as "CAP after 600000 ms" and the engine
 * locked out with PUMP_TIMEOUT.
 *
 * Both cases go through the real hub glue (water.c), store, engine and the SIMULATED relay file.
 * The path is chosen deterministically: no sleeping until "the right moment" in a race.
 *  - sample path: once the dwell has run out, a SAMPLE is the first input; then water_tick().
 *  - tick path:   once in DRY_DWELL, no more samples: only water_tick() until the pump starts.
 * Uses `hub -t` timings (warm-up 3 s, dwell 3 s, dose 3 s), so each case takes ~10 s of real time:
 * water.c reads CLOCK_MONOTONIC itself and there is no clock to inject. */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "common/exitcodes.h"
#include "hub/water.h"
#include "store/store.h"
#include "unit.h"

#define MS 1000000ull

static char root[] = "/tmp/plant-test-XXXXXX";
static int case_no;

struct hub {
    char dir[PATH_MAX];
    struct store s;
    struct water w;
};

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static void sleep_ms(unsigned ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/* As hub.c: relay OFF, store_open, water_open with test timings. */
static void hub_new(struct hub *h)
{
    snprintf(h->dir, sizeof h->dir, "%s/%d", root, ++case_no);
    memset(&h->s, 0, sizeof h->s);
    memset(&h->w, 0, sizeof h->w);
    struct store_recovery rec;
    CHECK(water_pump_off(&h->w, h->dir) == 0);
    CHECK(store_open(&h->s, h->dir, &rec) == 0);
    CHECK(water_open(&h->w, &h->s, h->dir, true) == 0);
}

static void hub_stop(struct hub *h)
{
    water_close(&h->w);
    store_close(&h->s);
}

/* One Uno line, as hub.c stores and passes it: soil raw, level distance in mm. */
static void sample(struct hub *h, int32_t soil, int32_t dist_mm)
{
    uint64_t t = now_ns();
    struct record rs = {.sensor_id = SENSOR_SOIL, .mono_ns = t, .wall_s = (int64_t)time(NULL), .value = soil};
    struct record rl = {.sensor_id = SENSOR_LEVEL, .mono_ns = t, .wall_s = (int64_t)time(NULL), .value = dist_mm};
    CHECK(store_append(&h->s, &rs, 0) == 0);
    CHECK(water_on_sample(&h->w, &rs) == 0);
    CHECK(store_append(&h->s, &rl, 0) == 0);
    CHECK(water_on_sample(&h->w, &rl) == 0);
}

/* "1" or "0" from the SIMULATED relay file. */
static int relay(const struct hub *h)
{
    char path[PATH_MAX + 16], c = '?';
    snprintf(path, sizeof path, "%s/pump.sim", h->dir);
    FILE *f = fopen(path, "r");
    if (f) {
        if (fread(&c, 1, 1, f) != 1)
            c = '?';
        fclose(f);
    }
    return c == '1';
}

/* Dry soil (20), tank well filled (80 mm down), one sample + one tick every 200 ms, until the
 * engine is in DRY_DWELL. Fails the case if it never gets there. */
static int reach_dry_dwell(struct hub *h)
{
    for (int i = 0; i < 100; i++) { /* 20 s at most */
        sample(h, 20, 80);
        CHECK(water_tick(&h->w) == 0);
        if (eng_phase(&h->w.e) == ENG_DRY_DWELL)
            return 1;
        sleep_ms(200);
    }
    CHECK(!"never reached DRY_DWELL");
    return 0;
}

/* After the pump started: keep it fed (sample + tick every 200 ms) until it is OFF again, and
 * check the relay stayed ON for the dose (3 s, -t), not ~0. Returns how long it was ON, in ms. */
static uint64_t run_dose(struct hub *h)
{
    uint64_t on_at = now_ns();
    CHECK(relay(h));
    CHECK(eng_phase(&h->w.e) == ENG_WATERING);
    CHECK(eng_lock_reason(&h->w.e) == ENG_LOCK_NONE);
    for (int i = 0; i < 50 && relay(h); i++) { /* 10 s at most */
        sleep_ms(200);
        sample(h, 20, 80);
        CHECK(water_tick(&h->w) == 0);
    }
    uint64_t ms = (now_ns() - on_at) / MS;
    printf("    relay ON for ~%llu ms; phase %s, lockout %s\n", (unsigned long long)ms,
           eng_phase_name(eng_phase(&h->w.e)), eng_lock_name(eng_lock_reason(&h->w.e)));
    CHECK(!relay(h));
    CHECK(ms >= 2800 && ms <= 4000); /* the 3 s test dose, give or take one 200 ms step */
    CHECK(eng_lock_reason(&h->w.e) != ENG_LOCK_PUMP_TIMEOUT);
    return ms;
}

/* What existing integration tests exercise (fakeuno sends every 200 ms, so a sample is almost
 * always the first input after the dwell runs out). */
static void test_start_from_sample_gives_full_dose(void)
{
    struct hub h;
    hub_new(&h);
    if (reach_dry_dwell(&h)) {
        sleep_ms(3300);              /* dwell (3 s) runs out with no input at all */
        sample(&h, 20, 80);          /* ...so this sample is what starts the pump */
        CHECK(relay(&h));
        CHECK(water_tick(&h.w) == 0); /* the hub's tick right after, as in hub.c */
        run_dose(&h);
    }
    hub_stop(&h);
}

/* What the real Uno cadence (~1 line / 1.0-1.1 s vs. the hub's 1000 ms poll timeout) makes
 * likely: the dwell runs out and the next input is the hub's own tick. */
static void test_start_from_tick_gives_full_dose(void)
{
    struct hub h;
    hub_new(&h);
    if (reach_dry_dwell(&h)) {
        int started = 0;
        for (int i = 0; i < 40 && !started; i++) { /* ticks only, every 100 ms, <= 4 s */
            sleep_ms(100);
            CHECK(water_tick(&h.w) == 0);
            started = eng_phase(&h.w.e) != ENG_DRY_DWELL;
        }
        CHECK(started);
        printf("    after the starting tick: relay %d, phase %s, lockout %s\n", relay(&h),
               eng_phase_name(eng_phase(&h.w.e)), eng_lock_name(eng_lock_reason(&h.w.e)));
        if (started && relay(&h))
            run_dose(&h);
        else
            CHECK(!"tick-driven START did not leave the relay ON");
    }
    hub_stop(&h);
}

int main(void)
{
    if (!mkdtemp(root)) {
        perror("mkdtemp");
        return 2;
    }
    RUN(test_start_from_sample_gives_full_dose);
    RUN(test_start_from_tick_gives_full_dose);
    char cmd[PATH_MAX + 16];
    snprintf(cmd, sizeof cmd, "rm -rf %s", root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", root);
    return unit_done("test_water_tick");
}
