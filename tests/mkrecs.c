/* Test helper: append chosen records to a log through the real store API (fixture values, not
 * measurements), for tests/it_plantweb.sh.
 *   mkrecs DIR [-o] SPEC ...   SPEC: soil=RAW | level=MM | noecho | KIND:VALUE (an engine event,
 *                              KIND a REC_EV_* number). Opening the store appends a START first.
 *                              Records are stamped with the current CLOCK_MONOTONIC and wall time,
 *                              or with -o as mono_ns 1 (an old reading, as mklog does).
 *   mkrecs -M                  print CLOCK_MONOTONIC in ms (for plant.log fixtures) and exit */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "store/store.h"

static int parse(const char *s, struct record *r)
{
    char *end;
    long v;
    errno = 0;
    if (strncmp(s, "soil=", 5) == 0 || strncmp(s, "level=", 6) == 0) {
        r->sensor_id = s[0] == 's' ? SENSOR_SOIL : SENSOR_LEVEL;
        const char *num = strchr(s, '=') + 1;
        v = strtol(num, &end, 10);
        if (errno || end == num || *end)
            return -1;
        r->value = (int32_t)v;
        return 0;
    }
    if (strcmp(s, "noecho") == 0) {
        r->sensor_id = SENSOR_LEVEL;
        r->flags = REC_F_NO_ECHO;
        return 0;
    }
    long kind = strtol(s, &end, 10);
    if (errno || end == s || *end != ':' || kind < 1 || kind > 15)
        return -1;
    const char *num = end + 1;
    v = strtol(num, &end, 0);
    if (errno || end == num || *end)
        return -1;
    r->sensor_id = SENSOR_SYSTEM;
    r->flags = REC_EVENT_FLAGS(kind);
    r->value = (int32_t)v;
    return 0;
}

int main(int argc, char **argv)
{
    struct timespec mono, wall;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    clock_gettime(CLOCK_REALTIME, &wall);
    if (argc == 2 && strcmp(argv[1], "-M") == 0) {
        printf("%lld\n", (long long)mono.tv_sec * 1000 + mono.tv_nsec / 1000000);
        return 0;
    }
    if (argc < 3) {
        fprintf(stderr, "usage: mkrecs DIR [-o] SPEC ... | mkrecs -M\n");
        return 1;
    }
    int first = 2, old = 0;
    if (strcmp(argv[2], "-o") == 0)
        old = 1, first = 3;
    struct store s = {0};
    struct store_recovery rec;
    int rc = store_open(&s, argv[1], &rec);
    if (rc != 0)
        return rc;
    for (int i = first; i < argc && rc == 0; i++) {
        struct record r = {0};
        if (parse(argv[i], &r) != 0) {
            fprintf(stderr, "mkrecs: bad record '%s'\n", argv[i]);
            rc = 1;
            break;
        }
        r.mono_ns = old ? 1 : (uint64_t)mono.tv_sec * 1000000000u + (uint64_t)mono.tv_nsec;
        r.wall_s = old ? 1 : (int64_t)wall.tv_sec;
        rc = store_append(&s, &r, 0);
    }
    int crc = store_close(&s);
    return rc ? rc : crc;
}
