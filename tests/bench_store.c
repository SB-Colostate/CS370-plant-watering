/* Evaluation helper (DESIGN §6 #1, EVALUATION.md): cost of the store's sync policies.
 *   bench_store DIR N durable|batch [INTERVAL_MS]
 * Appends N sample records to a fresh log in DIR (must not exist), one every INTERVAL_MS (default
 * 0 = back to back), and prints the distribution of the time each append took, in microseconds:
 *   durable  every record with STORE_DURABLE (write + fdatasync), as watering intents are saved
 *   batch    plain append: store_append() itself syncs every CFG_SYNC_MAX_RECORDS (50) records or
 *            CFG_SYNC_MAX_AGE_MS (10 s), the policy every sample goes through
 * The time includes the sync when one happens. Measures the machine it runs on: numbers from a PC
 * or WSL say nothing about the Pi's SD card. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "store/store.h"

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: bench_store DIR N durable|batch [INTERVAL_MS]\n");
        return 1;
    }
    struct stat st;
    if (stat(argv[1], &st) == 0) {
        fprintf(stderr, "bench_store: %s exists; give a new directory\n", argv[1]);
        return 1;
    }
    long n = atol(argv[2]);
    const char *mode = argv[3];
    long interval_ms = argc > 4 ? atol(argv[4]) : 0;
    int durable = strcmp(mode, "durable") == 0, batch = strcmp(mode, "batch") == 0;
    if (n <= 0 || (!durable && !batch) || interval_ms < 0) {
        fprintf(stderr, "bench_store: bad arguments\n");
        return 1;
    }
    uint64_t *us = malloc((size_t)n * sizeof *us);
    if (!us)
        return 2;

    struct store s = {0};
    struct store_recovery rec;
    int rc = store_open(&s, argv[1], &rec);
    if (rc != 0)
        return rc;
    uint64_t start = now_ns();
    for (long i = 0; i < n && rc == 0; i++) {
        struct record r = {.sensor_id = SENSOR_SOIL, .mono_ns = now_ns(), .wall_s = time(NULL),
                           .value = (int32_t)(i % 1024)};
        uint64_t t0 = now_ns();
        rc = store_append(&s, &r, durable ? STORE_DURABLE : 0);
        us[i] = (now_ns() - t0) / 1000;
        if (interval_ms > 0) {
            struct timespec d = {.tv_sec = interval_ms / 1000, .tv_nsec = (interval_ms % 1000) * 1000000L};
            nanosleep(&d, NULL);
        }
    }
    double secs = (double)(now_ns() - start) / 1e9;
    int crc = store_close(&s);
    if (rc != 0 || crc != 0) {
        fprintf(stderr, "bench_store: store error %d/%d\n", rc, crc);
        return rc ? rc : crc;
    }
    qsort(us, (size_t)n, sizeof *us, cmp_u64);
#define PCT(p) us[(size_t)((double)(n - 1) * (p))]
    printf("mode=%s n=%ld interval_ms=%ld syncs=%llu  append_us p50=%llu p90=%llu p99=%llu max=%llu"
           "  wall=%.2fs\n",
           mode, n, interval_ms, (unsigned long long)s.syncs, (unsigned long long)PCT(0.50),
           (unsigned long long)PCT(0.90), (unsigned long long)PCT(0.99), (unsigned long long)us[n - 1],
           secs);
    free(us);
    return 0;
}
