/* Supervisor restart delays (src/supervisor/backoff.c). No clock and no sleeping: every value
 * is computed from what the test passes in. */
#include <stdint.h>

#include "common/config.h"
#include "supervisor/backoff.h"
#include "unit.h"

/* DESIGN §2 values: 1, 2, 4, 8, 16, 32 s, then 60 s for good. */
static void test_doubles_then_caps(void)
{
    struct backoff b;
    backoff_init(&b, CFG_BACKOFF_MIN_MS, CFG_BACKOFF_MAX_MS, CFG_STABLE_UPTIME_MS);
    const uint32_t want[] = {1000, 2000, 4000, 8000, 16000, 32000, 60000, 60000, 60000};
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++)
        CHECK(backoff_next(&b, 0) == want[i]);
}

/* Stays at the cap however many times the child dies (no wrap-around after many doublings). */
static void test_cap_holds(void)
{
    struct backoff b;
    backoff_init(&b, CFG_BACKOFF_MIN_MS, CFG_BACKOFF_MAX_MS, CFG_STABLE_UPTIME_MS);
    uint32_t d = 0, prev = 0;
    for (int i = 0; i < 10000; i++) {
        d = backoff_next(&b, 0);
        CHECK(d >= prev);             /* never shrinks */
        CHECK(d <= CFG_BACKOFF_MAX_MS);
        prev = d;
    }
    CHECK(d == CFG_BACKOFF_MAX_MS);
}

/* A cap that isn't a power-of-two multiple of min is still the last value. */
static void test_short_test_values(void)
{
    struct backoff b;
    backoff_init(&b, 100, 1000, 3000);
    const uint32_t want[] = {100, 200, 400, 800, 1000, 1000};
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++)
        CHECK(backoff_next(&b, 0) == want[i]);
}

/* A huge max: the doubling itself must not overflow 32 bits. */
static void test_no_overflow(void)
{
    struct backoff b;
    backoff_init(&b, 3000000000u, UINT32_MAX, UINT32_MAX);
    CHECK(backoff_next(&b, 0) == 3000000000u);
    CHECK(backoff_next(&b, 0) == UINT32_MAX);
    CHECK(backoff_next(&b, 0) == UINT32_MAX);
}

/* Ran long enough: back to min, then doubling again from there. */
static void test_reset_after_stable_uptime(void)
{
    struct backoff b;
    backoff_init(&b, CFG_BACKOFF_MIN_MS, CFG_BACKOFF_MAX_MS, CFG_STABLE_UPTIME_MS);
    for (int i = 0; i < 8; i++)
        backoff_next(&b, 0); /* grown to the cap */
    CHECK(backoff_next(&b, 0) == CFG_BACKOFF_MAX_MS);
    CHECK(backoff_next(&b, CFG_STABLE_UPTIME_MS) == CFG_BACKOFF_MIN_MS); /* exactly stable */
    CHECK(backoff_next(&b, 0) == 2 * CFG_BACKOFF_MIN_MS);
    CHECK(backoff_next(&b, 0) == 4 * CFG_BACKOFF_MIN_MS);
    CHECK(backoff_next(&b, 10ULL * 24 * 3600 * 1000) == CFG_BACKOFF_MIN_MS); /* ran 10 days */
}

/* Just short of stable is not a reset: the delay keeps growing. */
static void test_no_reset_below_stable(void)
{
    struct backoff b;
    backoff_init(&b, CFG_BACKOFF_MIN_MS, CFG_BACKOFF_MAX_MS, CFG_STABLE_UPTIME_MS);
    CHECK(backoff_next(&b, CFG_STABLE_UPTIME_MS - 1) == 1000);
    CHECK(backoff_next(&b, CFG_STABLE_UPTIME_MS - 1) == 2000);
    CHECK(backoff_next(&b, CFG_STABLE_UPTIME_MS - 1) == 4000);
}

/* A child that dies right away (the sampler with no Uno) keeps growing to the cap; one that
 * then runs stable starts over, and dying fast again grows again. */
static void test_crash_loop_then_recover(void)
{
    struct backoff b;
    backoff_init(&b, 100, 1000, 3000);
    CHECK(backoff_next(&b, 5) == 100);
    CHECK(backoff_next(&b, 5) == 200);
    CHECK(backoff_next(&b, 5) == 400);
    CHECK(backoff_next(&b, 5) == 800);
    CHECK(backoff_next(&b, 5) == 1000);
    CHECK(backoff_next(&b, 5) == 1000);
    CHECK(backoff_next(&b, 3000) == 100);
    CHECK(backoff_next(&b, 5) == 200);
}

int main(void)
{
    RUN(test_doubles_then_caps);
    RUN(test_cap_holds);
    RUN(test_short_test_values);
    RUN(test_no_overflow);
    RUN(test_reset_after_stable_uptime);
    RUN(test_no_reset_below_stable);
    RUN(test_crash_loop_then_recover);
    return unit_done("test_backoff");
}
