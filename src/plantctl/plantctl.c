/* plantctl: read-only view of the log. Never opens anything for writing (I7). */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "analysis/engine.h" /* names of the watering engine's codes, for display only */
#include "common/exitcodes.h"
#include "common/paths.h"
#include "store/store.h"

static void usage(void)
{
    fprintf(stderr,
            "usage: plantctl [-d datadir] status\n"
            "       plantctl [-d datadir] tail [N]   (default N=20)\n");
}

static const char *event_name(unsigned kind)
{
    switch (kind) {
    case REC_EV_START: return "START";
    case REC_EV_RECOVERED: return "RECOVERED";
    case REC_EV_GAP: return "GAP";
    case REC_EV_SAMPLER_RESTART: return "SAMPLER_RESTART";
    case REC_EV_WATER_INTENT: return "WATER_INTENT";
    case REC_EV_DIAG: return "DIAG";
    case REC_EV_LOCKOUT: return "LOCKOUT";
    case REC_EV_ACK: return "ACK";
    case REC_EV_PHASE: return "PHASE";
    case REC_EV_BLOCKS: return "BLOCKS";
    case REC_EV_ACK_SAVED: return "ACK_SAVED";
    default: return "EVENT?";
    }
}

static const char *sensor_name(uint8_t id)
{
    switch (id) {
    case SENSOR_SYSTEM: return "system";
    case SENSOR_SOIL: return "soil";
    case SENSOR_LEVEL: return "level";
    default: return "sensor?";
    }
}

/* Human-readable value column. */
static void fmt_value(const struct record *r, char *out, size_t n)
{
    if (r->flags & REC_F_EVENT) {
        unsigned kind = REC_EVENT_KIND(r->flags);
        switch (kind) {
        case REC_EV_RECOVERED: snprintf(out, n, "%s dropped=%dB", event_name(kind), r->value); break;
        case REC_EV_GAP: snprintf(out, n, "%s missed=%d", event_name(kind), r->value); break;
        case REC_EV_SAMPLER_RESTART: snprintf(out, n, "%s pid=%d", event_name(kind), r->value); break;
        case REC_EV_WATER_INTENT: snprintf(out, n, "%s dose=%dms", event_name(kind), r->value); break;
        case REC_EV_DIAG: snprintf(out, n, "%s %s", event_name(kind), eng_diag_name((enum eng_diag)r->value)); break;
        case REC_EV_LOCKOUT: snprintf(out, n, "%s %s", event_name(kind), eng_lock_name((enum eng_lock)r->value)); break;
        case REC_EV_ACK: snprintf(out, n, "%s cleared=%s", event_name(kind), eng_lock_name((enum eng_lock)r->value)); break;
        case REC_EV_ACK_SAVED: snprintf(out, n, "%s %s", event_name(kind), eng_lock_name((enum eng_lock)r->value)); break;
        case REC_EV_PHASE: snprintf(out, n, "%s %s", event_name(kind), eng_phase_name((enum eng_phase)r->value)); break;
        case REC_EV_BLOCKS: snprintf(out, n, "%s 0x%02x", event_name(kind), (unsigned)r->value); break;
        default: snprintf(out, n, "%s", event_name(kind)); break;
        }
    } else if (r->sensor_id == SENSOR_LEVEL) {
        if (r->flags & REC_F_NO_ECHO)
            snprintf(out, n, "NO_ECHO");
        else
            snprintf(out, n, "%d.%d cm", r->value / 10, r->value % 10);
    } else {
        snprintf(out, n, "%d raw", r->value);
    }
}

static void fmt_wall(int64_t wall_s, char *out, size_t n)
{
    time_t t = (time_t)wall_s;
    struct tm tm;
    if (!localtime_r(&t, &tm) || strftime(out, n, "%Y-%m-%d %H:%M:%S", &tm) == 0)
        snprintf(out, n, "%lld", (long long)wall_s);
}

static void print_record(const struct record *r)
{
    char wall[32], val[48];
    fmt_wall(r->wall_s, wall, sizeof wall);
    fmt_value(r, val, sizeof val);
    printf("%8u  %s  %12.3f  %-6s  %s\n", r->seq, wall, (double)r->mono_ns / 1e9,
           sensor_name(r->sensor_id), val);
}

static uint64_t mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* Age from CLOCK_MONOTONIC; only meaningful if the record is from this boot. */
static void fmt_age(const struct record *r, char *out, size_t n)
{
    uint64_t now = mono_now();
    if (r->mono_ns > now)
        snprintf(out, n, "age ? (earlier boot)");
    else
        snprintf(out, n, "age %.1f s", (double)(now - r->mono_ns) / 1e9);
}

static int cmd_tail(const struct store_reader *rd, long n)
{
    uint32_t start = (n >= (long)rd->count) ? 0 : rd->count - (uint32_t)n;
    printf("%8s  %-19s  %12s  %-6s  %s\n", "seq", "wall", "mono_s", "sensor", "value");
    for (uint32_t i = start; i < rd->count; i++) {
        struct record r;
        int rc = store_reader_get(rd, i, &r);
        if (rc != 0) {
            fprintf(stderr, "plantctl: record %u unreadable (rc=%d)\n", i, rc);
            return rc;
        }
        print_record(&r);
    }
    return 0;
}

/* Log record -> engine event kind. Same mapping as the hub's replay (eng_kind in src/hub/water.c). */
static enum eng_event_kind eng_kind_of(const struct record *r)
{
    if (!(r->flags & REC_F_EVENT) || r->sensor_id != SENSOR_SYSTEM)
        return ENG_EV_NONE;
    switch (REC_EVENT_KIND(r->flags)) {
    case REC_EV_WATER_INTENT: return ENG_EV_WATER_INTENT;
    case REC_EV_DIAG: return ENG_EV_DIAG;
    case REC_EV_LOCKOUT: return ENG_EV_LOCKOUT;
    case REC_EV_ACK: return ENG_EV_ACK;
    case REC_EV_PHASE: return ENG_EV_PHASE;
    case REC_EV_BLOCKS: return ENG_EV_BLOCKS;
    case REC_EV_ACK_SAVED: return ENG_EV_ACK_SAVED;
    default: return ENG_EV_NONE;
    }
}

static void print_blocks(uint32_t b)
{
    printf("0x%02x", (unsigned)b);
    if (b == 0)
        printf(" none");
    for (unsigned i = 0; i < 32; i++)
        if (b & (1u << i))
            printf(" %s", eng_block_name(1u << i));
}

/* "(seq N at WALL)" */
static void print_at(const struct record *r)
{
    char wall[32];
    fmt_wall(r->wall_s, wall, sizeof wall);
    printf("(seq %u at %s)", r->seq, wall);
}

/* The watering engine's state, from the log only.
 *  - Lockout: the hub's own restart replay (eng_restore_event over every record, oldest first, then
 *    eng_restore_done), so plantctl reports exactly the lockout a hub would resume: LOCKOUT records,
 *    fault DIAGs, too many INCONCLUSIVE, an intent with no result, and ACK + ACK_SAVED pairs
 *    clearing them (an ACK alone does not).
 *  - Phase and blocks: the latest PHASE / BLOCKS record since the last START. They are not durable
 *    and are logged only on change, so older ones (an earlier hub run) are not shown.
 *  - Last diagnosis and last watering: the latest DIAG and WATER_INTENT, with the DIAG or LOCKOUT
 *    that closed that intent. */
static int engine_status(const struct store_reader *rd, int hub_running)
{
    struct eng_params p;
    struct eng e;
    eng_params_default(&p);
    if (eng_init(&e, &p, mono_now()) != 0) {
        printf("engine:     unknown (engine params invalid: %s)\n", eng_params_check(&p));
        return 0;
    }

    struct record phase = {0}, blocks = {0}, diag = {0}, intent = {0}, result = {0}, lock = {0};
    int have_phase = 0, have_blocks = 0, have_diag = 0, have_intent = 0, have_result = 0, have_lock = 0;
    for (uint32_t i = 0; i < rd->count; i++) {
        struct record r;
        int rc = store_reader_get(rd, i, &r);
        if (rc != 0) {
            fprintf(stderr, "plantctl: record %u unreadable (rc=%d)\n", i, rc);
            return rc;
        }
        enum eng_event_kind k = eng_kind_of(&r);
        eng_restore_event(&e, k, k == ENG_EV_NONE ? 0 : r.value, r.mono_ns);
        if (!(r.flags & REC_F_EVENT) || r.sensor_id != SENSOR_SYSTEM)
            continue;
        switch (REC_EVENT_KIND(r.flags)) {
        case REC_EV_START: have_phase = have_blocks = 0; break;
        case REC_EV_PHASE: phase = r, have_phase = 1; break;
        case REC_EV_BLOCKS: blocks = r, have_blocks = 1; break;
        case REC_EV_WATER_INTENT: intent = r, have_intent = 1, have_result = 0; break;
        case REC_EV_DIAG:
            diag = r, have_diag = 1;
            if (have_intent && !have_result)
                result = r, have_result = 1;
            break;
        case REC_EV_LOCKOUT:
            if (!have_lock)
                lock = r, have_lock = 1; /* the engine keeps the first reason */
            if (have_intent && !have_result)
                result = r, have_result = 1;
            break;
        }
        if (!e.r_locked)
            have_lock = 0; /* cleared by the replay itself (an ACK + ACK_SAVED pair) */
    }
    struct eng_out out;
    eng_restore_done(&e, &out);
    int derived = 0; /* restore found a lockout that has no LOCKOUT record yet */
    for (unsigned i = 0; i < out.n_events; i++)
        if (out.ev[i].kind == ENG_EV_LOCKOUT)
            derived = 1;
    enum eng_lock why = eng_lock_reason(&e);
    /* With a hub running, an intent without a result is the watering going on right now. */
    int in_progress = derived && why == ENG_LOCK_UNFINISHED_WATERING && hub_running == 1;
    int locked = eng_phase(&e) == ENG_LOCKOUT && !in_progress;

    printf("phase:      ");
    if (have_phase && (!locked || phase.value == ENG_LOCKOUT)) {
        printf("%s ", eng_phase_name((enum eng_phase)phase.value));
        print_at(&phase);
    } else if (locked) {
        printf("LOCKOUT (rebuilt from the log)");
    } else {
        printf("not logged since the last START");
    }
    printf("\nblocks:     ");
    if (have_blocks) {
        print_blocks((uint32_t)blocks.value);
        printf(" ");
        print_at(&blocks);
    } else {
        printf("not logged since the last START");
    }
    printf("\nlockout:    ");
    if (in_progress) {
        printf("none (watering in progress: intent seq %u has no result yet)", intent.seq);
    } else if (!locked) {
        printf("none");
    } else if (derived) {
        printf("%s (rebuilt from the log; no LOCKOUT record yet, the hub logs it when it starts)",
               eng_lock_name(why));
    } else {
        printf("%s ", eng_lock_name(why));
        if (have_lock && lock.value == (int32_t)why)
            print_at(&lock);
        else
            printf("(rebuilt from the log)");
    }
    printf("\nlast diag:  ");
    if (have_diag) {
        printf("%s ", eng_diag_name((enum eng_diag)diag.value));
        print_at(&diag);
    } else {
        printf("none");
    }
    printf("\nlast water: ");
    if (have_intent) {
        printf("dose %d ms ", intent.value);
        print_at(&intent);
        if (!have_result)
            printf(", no result yet");
        else if (REC_EVENT_KIND(result.flags) == REC_EV_DIAG)
            printf(", result DIAG %s (seq %u)", eng_diag_name((enum eng_diag)result.value), result.seq);
        else
            printf(", result LOCKOUT %s (seq %u)", eng_lock_name((enum eng_lock)result.value), result.seq);
    } else {
        printf("none");
    }
    printf("\n");
    if (hub_running != 1)
        printf("note:       no hub is running; phase and blocks are as last logged\n");
    return 0;
}

static int cmd_status(const struct store_reader *rd, const char *dir)
{
    int locked = store_locked(dir);
    printf("data dir:   %s\n", dir);
    printf("writer:     %s\n", locked == 1 ? "hub running (LOCK held)" : locked == 0 ? "none (no hub holds LOCK)" : "unknown");
    printf("records:    %u", rd->count);
    if (rd->count > 0)
        printf(" (last seq %u)", rd->count - 1);
    printf("\n");
    off_t valid = (off_t)rd->count * REC_SIZE;
    if (rd->file_size > valid)
        printf("torn tail:  %lld bytes past the valid prefix (cut on next hub start)\n",
               (long long)(rd->file_size - valid));

    /* Walk backwards until we've seen the latest of each kind. */
    struct record last_soil = {0}, last_level = {0}, last_start = {0}, last_recov = {0}, last_gap = {0};
    int have_soil = 0, have_level = 0, have_start = 0, have_recov = 0, have_gap = 0;
    for (uint32_t i = rd->count; i-- > 0;) {
        struct record r;
        int rc = store_reader_get(rd, i, &r);
        if (rc != 0) {
            fprintf(stderr, "plantctl: record %u unreadable (rc=%d)\n", i, rc);
            return rc;
        }
        if (r.flags & REC_F_EVENT) {
            unsigned k = REC_EVENT_KIND(r.flags);
            if (k == REC_EV_START && !have_start) last_start = r, have_start = 1;
            if (k == REC_EV_RECOVERED && !have_recov) last_recov = r, have_recov = 1;
            if (k == REC_EV_GAP && !have_gap) last_gap = r, have_gap = 1;
        } else if (r.sensor_id == SENSOR_SOIL && !have_soil) {
            last_soil = r, have_soil = 1;
        } else if (r.sensor_id == SENSOR_LEVEL && !have_level) {
            last_level = r, have_level = 1;
        }
        if (have_soil && have_level && have_start && have_recov && have_gap)
            break;
    }

    char val[48], age[40], wall[32];
    if (have_soil) {
        fmt_value(&last_soil, val, sizeof val);
        fmt_age(&last_soil, age, sizeof age);
        printf("soil:       %-14s seq %-8u %s\n", val, last_soil.seq, age);
    } else {
        printf("soil:       no samples\n");
    }
    if (have_level) {
        fmt_value(&last_level, val, sizeof val);
        fmt_age(&last_level, age, sizeof age);
        printf("level:      %-14s seq %-8u %s\n", val, last_level.seq, age);
    } else {
        printf("level:      no samples\n");
    }
    if (have_start) {
        fmt_wall(last_start.wall_s, wall, sizeof wall);
        printf("last START: seq %u at %s\n", last_start.seq, wall);
    }
    if (have_recov) {
        fmt_wall(last_recov.wall_s, wall, sizeof wall);
        printf("last RECOVERED: seq %u at %s, dropped %d bytes\n", last_recov.seq, wall, last_recov.value);
    } else {
        printf("last RECOVERED: none\n");
    }
    if (have_gap)
        printf("last GAP:   seq %u, missed %d\n", last_gap.seq, last_gap.value);
    return engine_status(rd, locked);
}

int main(int argc, char **argv)
{
    char dir[PATH_MAX];
    const char *dirarg = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "d:h")) != -1) {
        switch (opt) {
        case 'd': dirarg = optarg; break;
        default: usage(); return EXIT_USAGE;
        }
    }
    if (dirarg) {
        if (snprintf(dir, sizeof dir, "%s", dirarg) >= (int)sizeof dir) {
            fprintf(stderr, "plantctl: data dir path too long\n");
            return EXIT_USAGE;
        }
    } else if (default_data_dir(dir, sizeof dir) < 0) {
        fprintf(stderr, "plantctl: $HOME unset; pass -d datadir\n");
        return EXIT_USAGE;
    }
    if (optind >= argc) {
        usage();
        return EXIT_USAGE;
    }

    const char *cmd = argv[optind];
    long n = 20;
    if (strcmp(cmd, "tail") == 0 && optind + 1 < argc) {
        char *end;
        errno = 0;
        n = strtol(argv[optind + 1], &end, 10);
        if (errno || *end || n < 0) {
            fprintf(stderr, "plantctl: bad N '%s'\n", argv[optind + 1]);
            return EXIT_USAGE;
        }
    } else if (strcmp(cmd, "status") != 0 && strcmp(cmd, "tail") != 0) {
        usage();
        return EXIT_USAGE;
    }

    struct store_reader rd;
    int rc = store_reader_open(&rd, dir);
    if (rc != 0)
        return rc;
    rc = strcmp(cmd, "status") == 0 ? cmd_status(&rd, dir) : cmd_tail(&rd, n);
    store_reader_close(&rd);
    return rc;
}
