/* plantctl: read-only view of the log. Never opens anything for writing (I7). `plantctl ack` only
 * sends one datagram to the hub, which decides and does the logging. */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "analysis/engine.h" /* names of the watering engine's codes, for display only */
#include "common/config.h"
#include "common/exitcodes.h"
#include "common/msg.h"
#include "common/paths.h"
#include "store/store.h"

static void usage(void)
{
    fprintf(stderr,
            "usage: plantctl [-d datadir] status\n"
            "       plantctl [-d datadir] tail [N]   (default N=20)\n"
            "       plantctl [-d datadir] [-w ms] ack REASON\n"
            "           acknowledge the active lockout REASON (name or number); waits up to ms\n"
            "           (default 5000) for the hub to log it. Exit 0 acknowledged, 5 no active\n"
            "           lockout, 6 a different lockout is active, 7 hub not running/unreachable\n"
            "           or stopped, 8 no confirmation in time (still locked out)\n");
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

/* A sample the watering engine would count as a reading (engine.c take_sample): soil with no
 * flags and 0..1023; a level echo with no flags and value >= 0. NO_ECHO is a sample but not a
 * reading, so it never makes the level look fresh. Keep in step with take_sample. */
static int is_reading(const struct record *r)
{
    if (r->flags & REC_F_EVENT)
        return 0;
    if (r->sensor_id == SENSOR_SOIL)
        return r->flags == 0 && r->value >= 0 && r->value <= 1023;
    if (r->sensor_id == SENSOR_LEVEL)
        return r->flags == 0 && r->value >= 0;
    return 0;
}

/* How far a record's own two clocks may disagree with now's before we stop trusting its age.
 * wall_s has 1 s resolution and is stamped by the hub when the datagram arrives. */
#define SAME_BOOT_TOLERANCE_NS (5ull * 1000000000ull)

/* Age of record r in ns, or -1 if it can't be trusted. r->mono_ns is CLOCK_MONOTONIC, which starts
 * over at every boot, so an old reading from an earlier boot can have a small mono_ns and look
 * recent. A record is from this boot only if mono_ns is not in the future AND its wall-minus-mono
 * offset matches now's (the offset is the boot time, constant within a boot). A reboot, or a
 * wall-clock step since the record (NTP sync, date change), breaks that, and the age is unknown:
 * never shown as current. */
static int64_t reading_age_ns(const struct record *r, uint64_t now_mono, int64_t now_wall_ns)
{
    if (r->mono_ns > now_mono)
        return -1;
    int64_t rec_off = r->wall_s * 1000000000ll - (int64_t)r->mono_ns;
    int64_t now_off = now_wall_ns - (int64_t)now_mono;
    int64_t d = rec_off - now_off;
    if (d < 0)
        d = -d;
    if ((uint64_t)d > SAME_BOOT_TOLERANCE_NS)
        return -1;
    return (int64_t)(now_mono - r->mono_ns);
}

/* One sensor line: the latest sample of that sensor (as before), then whether the engine would
 * treat the sensor as fresh: a reading within the engine's own stale_ms (eng_params_default). */
static void print_sensor(const char *label, int have_last, const struct record *last, int have_reading,
                         const struct record *reading, uint32_t stale_ms)
{
    char val[48], rval[48];
    if (!have_last) {
        printf("%-11s no samples\n", label);
        return;
    }
    fmt_value(last, val, sizeof val);
    printf("%-11s %-14s seq %-8u ", label, val, last->seq);
    if (!have_reading) {
        printf("NO VALID READING in the log\n");
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    int64_t now_wall_ns = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
    int64_t age = reading_age_ns(reading, mono_now(), now_wall_ns);
    int same = reading->seq == last->seq;
    fmt_value(reading, rval, sizeof rval);
    if (age < 0)
        printf("STALE: age unknown (last reading is from an earlier boot or before a clock change)");
    else if ((uint64_t)age > (uint64_t)stale_ms * 1000000u)
        printf("STALE: no reading for %.1f s (engine limit %.1f s)", (double)age / 1e9, stale_ms / 1e3);
    else
        printf("fresh (reading %.1f s old)", (double)age / 1e9);
    if (!same)
        printf("; last reading %s (seq %u)", rval, reading->seq);
    printf("\n");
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

/* ---------------------------------------------------------------- plantctl ack */

/* Exit codes of `plantctl ack` (besides EXIT_USAGE and EXIT_SYSERR). */
enum {
    ACK_EXIT_NO_LOCKOUT = 5, /* no lockout is active: nothing sent */
    ACK_EXIT_MISMATCH = 6,   /* the active lockout has another reason: nothing sent */
    ACK_EXIT_NO_HUB = 7,     /* no hub running, could not send, or the hub stopped before confirming */
    ACK_EXIT_TIMEOUT = 8,    /* the hub did not log this acknowledgement in time: still locked out */
};

/* The lockout a hub would resume (or, with a hub running, is in), from the log only: the same
 * replay as engine_status. *why = ENG_LOCK_NONE if there is none. Returns 0 or a read error. */
static int replay_lock(const struct store_reader *rd, int hub_running, enum eng_lock *why)
{
    struct eng_params p;
    struct eng e;
    eng_params_default(&p);
    if (eng_init(&e, &p, mono_now()) != 0) {
        fprintf(stderr, "plantctl: engine params invalid: %s\n", eng_params_check(&p));
        return EXIT_USAGE;
    }
    for (uint32_t i = 0; i < rd->count; i++) {
        struct record r;
        int rc = store_reader_get(rd, i, &r);
        if (rc != 0) {
            fprintf(stderr, "plantctl: record %u unreadable (rc=%d)\n", i, rc);
            return rc;
        }
        enum eng_event_kind k = eng_kind_of(&r);
        eng_restore_event(&e, k, k == ENG_EV_NONE ? 0 : r.value, r.mono_ns);
    }
    struct eng_out out;
    eng_restore_done(&e, &out);
    int derived = 0;
    for (unsigned i = 0; i < out.n_events; i++)
        if (out.ev[i].kind == ENG_EV_LOCKOUT)
            derived = 1;
    *why = eng_phase(&e) == ENG_LOCKOUT ? eng_lock_reason(&e) : ENG_LOCK_NONE;
    /* With a hub running, an intent without a result is the watering going on now (as status). */
    if (derived && *why == ENG_LOCK_UNFINISHED_WATERING && hub_running == 1)
        *why = ENG_LOCK_NONE;
    return 0;
}

/* Opens the log, replays it: *hub = store_locked(dir), *why as replay_lock, *count = records. */
static int read_lock(const char *dir, int *hub, enum eng_lock *why, uint32_t *count)
{
    *hub = store_locked(dir);
    struct store_reader rd;
    int rc = store_reader_open(&rd, dir);
    if (rc != 0)
        return rc;
    rc = replay_lock(&rd, *hub, why);
    *count = rd.count;
    store_reader_close(&rd);
    return rc;
}

static int is_event(const struct record *r, unsigned kind, enum eng_lock reason)
{
    return (r->flags & REC_F_EVENT) && r->sensor_id == SENSOR_SYSTEM &&
           REC_EVENT_KIND(r->flags) == kind && r->value == (int32_t)reason;
}

/* Looks for a NEW pair: an ACK of `reason` at record index >= from, immediately followed by its
 * ACK_SAVED (the only sequence the hub's replay accepts). Records before `from` were in the log
 * before the request was sent, so an older pair never counts. *found = 1 (*ack_seq = the ACK's
 * seq) or 0; *saw_ack = an ACK of `reason` at >= from was seen. Returns 0 or a read error. */
static int find_new_pair(const char *dir, uint32_t from, enum eng_lock reason, int *found,
                         uint32_t *ack_seq, int *saw_ack)
{
    struct store_reader rd;
    int rc = store_reader_open(&rd, dir);
    if (rc != 0)
        return rc;
    int prev_ack = 0;
    *found = 0;
    for (uint32_t i = from; i < rd.count && !*found; i++) {
        struct record r;
        if ((rc = store_reader_get(&rd, i, &r)) != 0)
            break;
        if (prev_ack && is_event(&r, REC_EV_ACK_SAVED, reason))
            *found = 1, *ack_seq = r.seq - 1;
        prev_ack = is_event(&r, REC_EV_ACK, reason);
        if (prev_ack)
            *saw_ack = 1;
    }
    store_reader_close(&rd);
    return rc;
}

/* One MSG_ACK datagram to the hub's socket. Returns 0 or an errno value. */
static int send_ack(const char *dir, enum eng_lock reason)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    int n = snprintf(a.sun_path, sizeof a.sun_path, "%s/%s", dir, CFG_SOCK_FILE);
    if (n < 0 || (size_t)n >= sizeof a.sun_path)
        return ENAMETOOLONG;
    struct plant_msg m = {
        .magic = MSG_MAGIC,
        .version = MSG_VERSION,
        .type = MSG_ACK,
        .sampler_pid = (uint32_t)getpid(),
        .sensor_id = SENSOR_SYSTEM,
        .mono_ns = mono_now(),
        .value = (int32_t)reason,
    };
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return errno;
    int err = 0;
    if (sendto(fd, &m, sizeof m, MSG_DONTWAIT, (struct sockaddr *)&a, sizeof a) != (ssize_t)sizeof m)
        err = errno ? errno : EIO;
    close(fd);
    return err;
}

static int parse_lock(const char *s, enum eng_lock *out)
{
    for (int l = ENG_LOCK_PUMP_NO_FLOW; l <= ENG_LOCK_TOO_MANY_INCONCLUSIVE; l++)
        if (strcmp(s, eng_lock_name((enum eng_lock)l)) == 0) {
            *out = (enum eng_lock)l;
            return 0;
        }
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno || end == s || *end || v < ENG_LOCK_PUMP_NO_FLOW || v > ENG_LOCK_TOO_MANY_INCONCLUSIVE)
        return -1;
    *out = (enum eng_lock)v;
    return 0;
}

static void sleep_ms(long ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
    }
}

/* plantctl ack REASON: asks the hub to acknowledge the active lockout REASON and waits for the
 * hub to log it. plantctl's own check of the log only avoids pointless requests; the hub decides
 * (water_ack: it applies only if the hub is locked out for REASON when the message arrives). The
 * only success is a NEW ACK + ACK_SAVED pair for REASON in the log. */
static int cmd_ack(const char *dir, enum eng_lock reason, long wait_ms)
{
    int hub;
    enum eng_lock why;
    uint32_t from;
    int rc = read_lock(dir, &hub, &why, &from);
    if (rc != 0)
        return rc;
    if (why == ENG_LOCK_NONE) {
        printf("plantctl: no active lockout: nothing to acknowledge (nothing sent)\n");
        return ACK_EXIT_NO_LOCKOUT;
    }
    if (why != reason) {
        printf("plantctl: the active lockout is %s, not %s: nothing sent\n", eng_lock_name(why),
               eng_lock_name(reason));
        return ACK_EXIT_MISMATCH;
    }
    if (hub != 1) {
        printf("plantctl: no hub is running (LOCK not held): nothing sent; still locked out (%s)\n",
               eng_lock_name(why));
        return ACK_EXIT_NO_HUB;
    }
    int err = send_ack(dir, reason);
    if (err != 0) {
        printf("plantctl: cannot reach the hub at %s/%s: %s; still locked out (%s)\n", dir,
               CFG_SOCK_FILE, strerror(err), eng_lock_name(why));
        return ACK_EXIT_NO_HUB;
    }

    uint32_t ack_seq = 0;
    int saw_ack = 0;
    for (long waited = 0;; waited += 50) {
        int alive = store_locked(dir) == 1; /* before the search, so a pair saved just before the
                                               hub stopped is still found below */
        int found;
        if ((rc = find_new_pair(dir, from, reason, &found, &ack_seq, &saw_ack)) != 0)
            return rc;
        if (found) {
            printf("plantctl: %s acknowledged: ACK (seq %u) and ACK_SAVED (seq %u) saved; lockout "
                   "cleared\n", eng_lock_name(reason), ack_seq, ack_seq + 1);
            return EXIT_OK;
        }
        if (!alive) {
            printf("plantctl: the hub stopped before confirming%s; still locked out (%s)\n",
                   saw_ack ? " (an ACK was logged without its ACK_SAVED)" : "", eng_lock_name(reason));
            return ACK_EXIT_NO_HUB;
        }
        if (waited >= wait_ms)
            break;
        sleep_ms(50);
    }

    /* No confirmation: say what the log shows now (the hub may have rejected or ignored it). */
    if ((rc = read_lock(dir, &hub, &why, &from)) != 0)
        return rc;
    if (why == ENG_LOCK_NONE) {
        printf("plantctl: no confirmation for this request, and no lockout is active now\n");
        return ACK_EXIT_NO_LOCKOUT;
    }
    if (why != reason) {
        printf("plantctl: no confirmation; the active lockout is now %s\n", eng_lock_name(why));
        return ACK_EXIT_MISMATCH;
    }
    printf("plantctl: the hub did not confirm within %ld ms%s; still locked out (%s); see the "
           "hub's log\n", wait_ms, saw_ack ? " (an ACK was logged without its ACK_SAVED)" : "",
           eng_lock_name(reason));
    return ACK_EXIT_TIMEOUT;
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
    struct record read_soil = {0}, read_level = {0}; /* latest READING of each (see is_reading) */
    int have_soil = 0, have_level = 0, have_start = 0, have_recov = 0, have_gap = 0;
    int have_rsoil = 0, have_rlevel = 0;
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
        } else if (r.sensor_id == SENSOR_SOIL) {
            if (!have_soil)
                last_soil = r, have_soil = 1;
            if (!have_rsoil && is_reading(&r))
                read_soil = r, have_rsoil = 1;
        } else if (r.sensor_id == SENSOR_LEVEL) {
            if (!have_level)
                last_level = r, have_level = 1;
            if (!have_rlevel && is_reading(&r))
                read_level = r, have_rlevel = 1;
        }
        if (have_rsoil && have_rlevel && have_start && have_recov && have_gap)
            break;
    }

    struct eng_params p;
    eng_params_default(&p); /* the same stale_ms the hub's engine uses (hub -t doesn't change it) */
    char wall[32];
    print_sensor("soil:", have_soil, &last_soil, have_rsoil, &read_soil, p.stale_ms);
    print_sensor("level:", have_level, &last_level, have_rlevel, &read_level, p.stale_ms);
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
    long wait_ms = 5000;
    while ((opt = getopt(argc, argv, "d:hw:")) != -1) {
        switch (opt) {
        case 'd': dirarg = optarg; break;
        case 'w': {
            char *end;
            errno = 0;
            wait_ms = strtol(optarg, &end, 10);
            if (errno || end == optarg || *end || wait_ms < 0 || wait_ms > 600000) {
                fprintf(stderr, "plantctl: bad -w '%s' (0..600000 ms)\n", optarg);
                return EXIT_USAGE;
            }
            break;
        }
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
    if (strcmp(cmd, "ack") == 0) {
        enum eng_lock reason;
        if (optind + 2 != argc || parse_lock(argv[optind + 1], &reason) != 0) {
            if (optind + 1 < argc)
                fprintf(stderr, "plantctl: unknown lockout reason '%s'\n", argv[optind + 1]);
            usage();
            return EXIT_USAGE;
        }
        return cmd_ack(dir, reason, wait_ms);
    }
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
