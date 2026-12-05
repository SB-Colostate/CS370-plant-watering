/* Test helper: a log of watering-engine event records (fixture values, not measurements), written
 * through the real store API.
 *   mkevents DIR                    one record of each engine event kind (the default fixture)
 *   mkevents DIR KIND:VALUE ...     these records, in order (KIND is a REC_EV_* number); appended
 *                                   after the START that opening the store writes */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "store/store.h"

struct ev {
    unsigned kind;
    int32_t value;
};

static int parse_ev(const char *arg, struct ev *out)
{
    char *end;
    errno = 0;
    long kind = strtol(arg, &end, 10);
    if (errno || end == arg || *end != ':' || kind < 1 || kind > 15)
        return -1;
    const char *v = end + 1;
    long value = strtol(v, &end, 0);
    if (errno || end == v || *end || value < INT32_MIN || value > INT32_MAX)
        return -1;
    *out = (struct ev){(unsigned)kind, (int32_t)value};
    return 0;
}

int main(int argc, char **argv)
{
    /* kind, value: intent 20 s, DIAG OK (1), LOCKOUT UNFINISHED_WATERING (5), ACK and ACK_SAVED of
     * UNFINISHED_WATERING (5), PHASE WATERING (3), BLOCKS 0x41 (SOIL_STALE | RATE_LIMIT) */
    static const struct ev fixture[] = {
        {REC_EV_WATER_INTENT, 20000}, {REC_EV_DIAG, 1}, {REC_EV_LOCKOUT, 5},
        {REC_EV_ACK, 5},              {REC_EV_ACK_SAVED, 5}, {REC_EV_PHASE, 3},
        {REC_EV_BLOCKS, 0x41},
    };
    enum { MAX_EV = 64 };
    struct ev evs[MAX_EV];
    size_t n = 0;

    if (argc < 2 || argc - 2 > MAX_EV) {
        fprintf(stderr, "usage: mkevents <dir> [KIND:VALUE ...] (at most %d)\n", MAX_EV);
        return 1;
    }
    if (argc == 2) {
        for (; n < sizeof fixture / sizeof fixture[0]; n++)
            evs[n] = fixture[n];
    } else {
        for (int i = 2; i < argc; i++, n++)
            if (parse_ev(argv[i], &evs[n]) != 0) {
                fprintf(stderr, "mkevents: bad record '%s' (want KIND:VALUE)\n", argv[i]);
                return 1;
            }
    }

    struct store s = {0};
    struct store_recovery rec;
    int rc = store_open(&s, argv[1], &rec);
    if (rc != 0)
        return rc;
    for (size_t i = 0; i < n && rc == 0; i++) {
        struct record r = {.sensor_id = SENSOR_SYSTEM, .flags = REC_EVENT_FLAGS(evs[i].kind), .mono_ns = 1,
                           .wall_s = 1, .value = evs[i].value};
        rc = store_append(&s, &r, STORE_DURABLE);
    }
    int crc = store_close(&s);
    return rc ? rc : crc;
}
