/* Restart delays for the supervisor (DESIGN §2: 1 s -> 60 s). Pure arithmetic: no clock, no
 * sleeping, so tests/test_backoff.c checks it directly. */
#ifndef PLANT_BACKOFF_H
#define PLANT_BACKOFF_H

#include <stdint.h>

struct backoff {
    uint32_t min_ms;  /* first delay */
    uint32_t max_ms;    /* delays never exceed this */
    uint32_t stable_ms; /* a child that ran this long before dying starts again from min_ms */
    uint32_t next_ms;   /* the delay the next restart gets */
};

/* min_ms > 0 and min_ms <= max_ms. */
void backoff_init(struct backoff *b, uint32_t min_ms, uint32_t max_ms, uint32_t stable_ms);

/* A child died after running uptime_ms: returns how long to wait before restarting it. The
 * first delay is min_ms, each later one doubles, capped at max_ms. If the child ran at least
 * stable_ms, it was healthy: the delay goes back to min_ms (and doubles again from there).
 * The caller measures uptime_ms (CLOCK_MONOTONIC), so tests pass any value without sleeping. */
uint32_t backoff_next(struct backoff *b, uint64_t uptime_ms);

#endif
