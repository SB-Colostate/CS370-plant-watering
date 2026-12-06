#include "supervisor/backoff.h"

void backoff_init(struct backoff *b, uint32_t min_ms, uint32_t max_ms, uint32_t stable_ms)
{
    b->min_ms = min_ms;
    b->max_ms = max_ms;
    b->stable_ms = stable_ms;
    b->next_ms = min_ms;
}

uint32_t backoff_next(struct backoff *b, uint64_t uptime_ms)
{
    if (uptime_ms >= b->stable_ms)
        b->next_ms = b->min_ms;
    uint32_t delay = b->next_ms;
    uint64_t doubled = (uint64_t)b->next_ms * 2; /* 64-bit: can't wrap before the cap */
    b->next_ms = doubled > b->max_ms ? b->max_ms : (uint32_t)doubled;
    return delay;
}
