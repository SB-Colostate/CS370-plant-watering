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
    backoff_init(&b, CFG_BACKOFF_MIN_MS, CFG_BACKOFF_MAX_MS);
    const uint32_t want[] = {1000, 2000, 4000, 8000, 16000, 32000, 60000, 60000, 60000};
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++)
        CHECK(backoff_next(&b) == want[i]);
}

/* Stays at the cap however many times the child dies (no wrap-around after many doublings). */
static void test_cap_holds(void)
{
    struct backoff b;
    backoff_init(&b, CFG_BACKOFF_MIN_MS, CFG_BACKOFF_MAX_MS);
    uint32_t d = 0, prev = 0;
    for (int i = 0; i < 10000; i++) {
        d = backoff_next(&b);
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
    backoff_init(&b, 100, 1000);
    const uint32_t want[] = {100, 200, 400, 800, 1000, 1000};
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++)
        CHECK(backoff_next(&b) == want[i]);
}

/* A huge max: the doubling itself must not overflow 32 bits. */
static void test_no_overflow(void)
{
    struct backoff b;
    backoff_init(&b, 3000000000u, UINT32_MAX);
    CHECK(backoff_next(&b) == 3000000000u);
    CHECK(backoff_next(&b) == UINT32_MAX);
    CHECK(backoff_next(&b) == UINT32_MAX);
}

int main(void)
{
    RUN(test_doubles_then_caps);
    RUN(test_cap_holds);
    RUN(test_short_test_values);
    RUN(test_no_overflow);
    return unit_done("test_backoff");
}
