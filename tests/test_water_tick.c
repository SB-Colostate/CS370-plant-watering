/* Regression: a START that comes out of water_tick() (the dwell expires between two samples)
 * must give the full dose, exactly as a START that comes out of water_on_sample() does.
 * Found on the Pi on 2026-12-06 (scenario (a), simulated sensors and SIMULATED relay): with pump
 * control inside the hub, a tick-driven start was switched OFF ~2 ms after ON as "CAP after
 * 600000 ms" and the engine locked out with PUMP_TIMEOUT (fixed in #27).
 *
 * Pump control now runs in pumpd (PR B), so both paths are checked end to end against a REAL
 * pumpd --sim process (SIMULATED relay file, no hardware), through the real hub glue (water.c,
 * pumplink.c), store and engine. The path is chosen deterministically:
 *  - sample path: once the dwell has run out, a SAMPLE is the first input; then water_tick().
 *  - tick path:   once in DRY_DWELL, no more samples: only water_tick() until the start.
 * Each must run the whole 3 s test dose (hub -t timings), end DOSE_DONE, log WATER_END with
 * pumpd's runtime, and reach VERIFYING (no lockout). pumpd is found next to this binary.
 * ~10 s of real time per case: water.c reads CLOCK_MONOTONIC itself. */
#include <limits.h>
#include <libgen.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "actuator/pump.h"
#include "common/exitcodes.h"
#include "hub/water.h"
#include "store/store.h"
#include "unit.h"

#define MS 1000000ull

static char root[] = "/tmp/plant-test-XXXXXX";
static int case_no;
static char pumpd_path[PATH_MAX];

struct hub {
    char dir[PATH_MAX];
    struct store s;
    struct water w;
    pid_t pumpd;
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

/* A real pumpd --sim on dir; returns once its socket exists (or fails the case). */
static pid_t start_pumpd(const char *dir)
{
    pid_t pid = fork();
    if (pid == 0) {
        execl(pumpd_path, "pumpd", "--sim", "-d", dir, (char *)NULL);
        _exit(127);
    }
    char sock[PATH_MAX + 16];
    snprintf(sock, sizeof sock, "%s/pumpd.sock", dir);
    struct stat st;
    for (int i = 0; i < 100 && stat(sock, &st) != 0; i++)
        sleep_ms(50);
    CHECK(stat(sock, &st) == 0);
    return pid;
}

/* As hub.c: water_init, store_open, water_open with test timings; then pumpd and the link up. */
static void hub_new(struct hub *h)
{
    snprintf(h->dir, sizeof h->dir, "%s/%d", root, ++case_no);
    CHECK(mkdir(h->dir, 0700) == 0);
    memset(&h->s, 0, sizeof h->s);
    memset(&h->w, 0, sizeof h->w);
    h->pumpd = start_pumpd(h->dir);
    struct store_recovery rec;
    water_init(&h->w, h->dir);
    CHECK(store_open(&h->s, h->dir, &rec) == 0);
    CHECK(water_open(&h->w, &h->s, h->dir, true) == 0);
    for (int i = 0; i < 30 && !pumplink_up(&h->w.link); i++) {
        CHECK(water_tick(&h->w) == 0);
        sleep_ms(100);
    }
    CHECK(pumplink_up(&h->w.link));
}

static void hub_stop(struct hub *h)
{
    water_close(&h->w);
    store_close(&h->s);
    kill(h->pumpd, SIGTERM);
    int st;
    CHECK(waitpid(h->pumpd, &st, 0) == h->pumpd && WIFEXITED(st) && WEXITSTATUS(st) == 0);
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

/* "1" or "0" from pumpd's SIMULATED relay file. */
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

/* The last WATER_END in the log: its value, or -1 if there is none. */
static int32_t last_water_end(const struct hub *h)
{
    struct store_reader rd;
    int32_t v = -1;
    if (store_reader_open(&rd, h->dir) != 0)
        return -1;
    for (uint32_t i = 0; i < rd.count; i++) {
        struct record r;
        if (store_reader_get(&rd, i, &r) == 0 && (r.flags & REC_F_EVENT) &&
            REC_EVENT_KIND(r.flags) == REC_EV_WATER_END)
            v = r.value;
    }
    store_reader_close(&rd);
    return v;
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

/* After the START: ticks until pumpd confirms (WATERING, relay ON), then keep it fed (sample +
 * tick every 200 ms) until the dose ends. Checks the whole 3 s dose ran, DOSE_DONE in WATER_END,
 * and VERIFYING with no lockout. */
static void run_dose(struct hub *h)
{
    for (int i = 0; i < 20 && eng_phase(&h->w.e) == ENG_START_REQUESTED; i++) {
        sleep_ms(20);
        CHECK(water_tick(&h->w) == 0);
    }
    CHECK(eng_phase(&h->w.e) == ENG_WATERING);
    CHECK(relay(h));
    for (int i = 0; i < 50 && eng_phase(&h->w.e) == ENG_WATERING; i++) { /* 10 s at most */
        sleep_ms(200);
        sample(h, 20, 80);
        CHECK(water_tick(&h->w) == 0);
    }
    int32_t end = last_water_end(h);
    uint32_t ran = end < 0 ? 0 : ENG_WATER_END_RAN_MS(end);
    printf("    pumpd ran the pump %u ms (%s); phase %s, lockout %s\n", ran,
           end < 0 ? "no WATER_END" : pump_end_name((enum pump_end)ENG_WATER_END_WHY(end)),
           eng_phase_name(eng_phase(&h->w.e)), eng_lock_name(eng_lock_reason(&h->w.e)));
    CHECK(!relay(h));
    CHECK(end >= 0 && ENG_WATER_END_WHY(end) == PUMP_END_DOSE_DONE);
    CHECK(ran >= 3000 && ran <= 3200); /* the 3 s test dose; pumpd ticks every 100 ms */
    CHECK(eng_phase(&h->w.e) == ENG_VERIFYING && eng_lock_reason(&h->w.e) == ENG_LOCK_NONE);
}

/* The dwell runs out with no input at all; a SAMPLE is what starts the watering. */
static void test_start_from_sample_gives_full_dose(void)
{
    struct hub h;
    hub_new(&h);
    if (reach_dry_dwell(&h)) {
        for (int i = 0; i < 33; i++) { /* 3.3 s: keep the link fed (ALIVE), no samples */
            sleep_ms(100);
            if (i % 5 == 4) /* not the engine: only the link, so the dwell end is not seen yet */
                CHECK(pumplink_up(&h.w.link));
        }
        sample(&h, 20, 80);
        CHECK(eng_phase(&h.w.e) == ENG_START_REQUESTED); /* started by the sample */
        CHECK(water_tick(&h.w) == 0);
        run_dose(&h);
    }
    hub_stop(&h);
}

/* The dwell runs out and the next input is the hub's own tick (the real Uno's ~1 s cadence
 * against the deadline wake makes this the usual case). */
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
        CHECK(eng_phase(&h.w.e) == ENG_START_REQUESTED || eng_phase(&h.w.e) == ENG_WATERING);
        if (started)
            run_dose(&h);
    }
    hub_stop(&h);
}

int main(int argc, char **argv)
{
    (void)argc;
    char self[PATH_MAX];
    snprintf(self, sizeof self, "%s", argv[0]);
    snprintf(pumpd_path, sizeof pumpd_path, "%s/pumpd", dirname(self));
    if (access(pumpd_path, X_OK) != 0) {
        fprintf(stderr, "test_water_tick: %s not found (build it first)\n", pumpd_path);
        return 2;
    }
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
