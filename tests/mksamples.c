/* Test helper: sensor samples with chosen ages, written through the real store API, for the
 * freshness lines of `plantctl status` (fixture values, not measurements).
 *   mksamples DIR SPEC ...
 * SPEC is one of
 *   soil:VALUE:AGE_MS[:WALL_AGE_MS]    a soil sample AGE_MS old by CLOCK_MONOTONIC
 *   level:VALUE:AGE_MS[:WALL_AGE_MS]   a level sample (VALUE in mm, or "noecho")
 *   restart                            close and reopen the store, as a hub restart does
 * WALL_AGE_MS (default AGE_MS) sets wall_s apart from mono_ns: a different value fakes a record
 * from an earlier boot, or one written before a wall-clock step. A negative AGE_MS puts mono_ns in
 * the future (also an earlier boot). Opening the store writes a START, as the hub does. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "store/store.h"

static int64_t clock_ns(clockid_t c)
{
    struct timespec ts;
    clock_gettime(c, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static int parse_ll(const char *s, long long *out)
{
    char *end;
    errno = 0;
    *out = strtoll(s, &end, 10);
    return (errno || end == s || *end) ? -1 : 0;
}

static int parse_sample(const char *arg, struct record *r)
{
    char buf[128];
    if (strlen(arg) >= sizeof buf)
        return -1;
    strcpy(buf, arg);
    char *sensor = strtok(buf, ":"), *value = strtok(NULL, ":"), *age = strtok(NULL, ":");
    char *wall_age = strtok(NULL, ":");
    if (!sensor || !value || !age || strtok(NULL, ":"))
        return -1;
    memset(r, 0, sizeof *r);
    if (strcmp(sensor, "soil") == 0)
        r->sensor_id = SENSOR_SOIL;
    else if (strcmp(sensor, "level") == 0)
        r->sensor_id = SENSOR_LEVEL;
    else
        return -1;
    long long v, a, wa;
    if (r->sensor_id == SENSOR_LEVEL && strcmp(value, "noecho") == 0) {
        r->flags = REC_F_NO_ECHO;
    } else {
        if (parse_ll(value, &v) || v < INT32_MIN || v > INT32_MAX)
            return -1;
        r->value = (int32_t)v;
    }
    if (parse_ll(age, &a))
        return -1;
    wa = a;
    if (wall_age && parse_ll(wall_age, &wa))
        return -1;
    int64_t mono = clock_ns(CLOCK_MONOTONIC) - a * 1000000ll;
    if (mono < 1)
        return -1;
    r->mono_ns = (uint64_t)mono;
    r->wall_s = (clock_ns(CLOCK_REALTIME) - wa * 1000000ll) / 1000000000ll;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: mksamples DIR SPEC ...\n");
        return 1;
    }
    struct store s = {0};
    struct store_recovery rec;
    int rc = store_open(&s, argv[1], &rec);
    for (int i = 2; i < argc && rc == 0; i++) {
        if (strcmp(argv[i], "restart") == 0) {
            if ((rc = store_close(&s)) == 0) {
                memset(&s, 0, sizeof s);
                rc = store_open(&s, argv[1], &rec);
            }
            continue;
        }
        struct record r;
        if (parse_sample(argv[i], &r) != 0) {
            fprintf(stderr, "mksamples: bad spec '%s'\n", argv[i]);
            store_close(&s);
            return 1;
        }
        rc = store_append(&s, &r, 0);
    }
    if (rc != 0)
        return rc;
    return store_close(&s);
}
