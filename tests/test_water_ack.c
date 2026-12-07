/* water_ack(): the hub-side acknowledgement path, through the real store, engine and hub glue
 * (no pumpd: the link stays down, which the ack path does not need). A lockout is cleared only after BOTH the ACK and its ACK_SAVED were
 * saved durably, and replay after a restart clears it only for that adjacent pair.
 * Save failures are injected without touching the store code:
 *   - write() fails: RLIMIT_FSIZE (as test_store does);
 *   - fdatasync() fails: the log's fd is pointed at a pipe for one call (write succeeds,
 *     fdatasync gives EINVAL), then put back. */
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common/config.h"
#include "common/exitcodes.h"
#include "hub/water.h"
#include "store/store.h"
#include "unit.h"

static char root[] = "/tmp/plant-test-XXXXXX";
static int case_no;

struct hub {
    char dir[PATH_MAX];
    struct store s;
    struct water w;
};

/* A log holding one durable LOCKOUT record for `why`, written the way the hub writes it. */
static void make_locked_log(const char *dir, enum eng_lock why)
{
    struct store s = {0};
    struct store_recovery rec;
    CHECK(store_open(&s, dir, &rec) == 0);
    struct record r = {.sensor_id = SENSOR_SYSTEM, .flags = REC_EVENT_FLAGS(REC_EV_LOCKOUT), .mono_ns = 1,
                       .wall_s = 1, .value = (int32_t)why};
    CHECK(store_append(&s, &r, STORE_DURABLE) == 0);
    CHECK(store_close(&s) == 0);
}

/* Starts a "hub" on dir the way hub.c does: water_init, store_open, water_open (replay). */
static void hub_start(struct hub *h)
{
    memset(&h->s, 0, sizeof h->s);
    memset(&h->w, 0, sizeof h->w);
    struct store_recovery rec;
    water_init(&h->w, h->dir);
    CHECK(store_open(&h->s, h->dir, &rec) == 0);
    CHECK(water_open(&h->w, &h->s, h->dir, false) == 0);
}

static void hub_stop(struct hub *h)
{
    water_close(&h->w);
    store_close(&h->s);
}

/* A fresh data dir; locked out for `why` unless it is ENG_LOCK_NONE. Hub started. */
static void hub_new(struct hub *h, enum eng_lock why)
{
    snprintf(h->dir, sizeof h->dir, "%s/%d", root, ++case_no);
    if (why != ENG_LOCK_NONE)
        make_locked_log(h->dir, why);
    hub_start(h);
}

/* Records of event kind `kind` in the log on disk, read the way plantctl reads it. The seq and
 * value of the last one go to *seq / *value if not NULL. */
static int count_kind(const char *dir, unsigned kind, uint32_t *seq, int32_t *value)
{
    struct store_reader rd;
    int n = 0;
    if (store_reader_open(&rd, dir) != 0)
        return -1;
    for (uint32_t i = 0; i < rd.count; i++) {
        struct record r;
        if (store_reader_get(&rd, i, &r) != 0) {
            n = -1;
            break;
        }
        if ((r.flags & REC_F_EVENT) && REC_EVENT_KIND(r.flags) == kind) {
            n++;
            if (seq)
                *seq = r.seq;
            if (value)
                *value = r.value;
        }
    }
    store_reader_close(&rd);
    return n;
}
#define ACKS(dir) count_kind((dir), REC_EV_ACK, NULL, NULL)
#define ACK_SAVEDS(dir) count_kind((dir), REC_EV_ACK_SAVED, NULL, NULL)

static int locked_out(const struct hub *h, enum eng_lock why)
{
    return eng_phase(&h->w.e) == ENG_LOCKOUT && eng_lock_reason(&h->w.e) == why;
}

/* Points the log's fd at a pipe for one water_ack call: writes succeed, fdatasync fails. What
 * the store wrote is returned in buf (*n bytes). */
static int ack_with_failing_sync(struct hub *h, enum eng_lock why, uint8_t *buf, size_t cap, ssize_t *n)
{
    int p[2];
    CHECK(pipe(p) == 0);
    int saved_fd = dup(h->s.fd);
    CHECK(saved_fd >= 0);
    CHECK(dup2(p[1], h->s.fd) == h->s.fd);
    int rc = water_ack(&h->w, why);
    CHECK(dup2(saved_fd, h->s.fd) == h->s.fd);
    close(saved_fd);
    close(p[1]);
    *n = read(p[0], buf, cap);
    close(p[0]);
    return rc;
}

/* ---------------------------------------------------------------- the successful path */

static void test_ack_clears_and_survives_restart(void)
{
    struct hub h;
    hub_new(&h, ENG_LOCK_PUMP_NO_FLOW);
    CHECK(locked_out(&h, ENG_LOCK_PUMP_NO_FLOW));
    uint64_t syncs = h.s.syncs;

    CHECK(water_ack(&h.w, ENG_LOCK_PUMP_NO_FLOW) == 0);
    CHECK(eng_phase(&h.w.e) == ENG_IDLE);
    CHECK(eng_lock_reason(&h.w.e) == ENG_LOCK_NONE);
    uint32_t ack_seq = 0, saved_seq = 0;
    int32_t ack_v = -1, saved_v = -1;
    CHECK(count_kind(h.dir, REC_EV_ACK, &ack_seq, &ack_v) == 1 && ack_v == ENG_LOCK_PUMP_NO_FLOW);
    CHECK(count_kind(h.dir, REC_EV_ACK_SAVED, &saved_seq, &saved_v) == 1 && saved_v == ENG_LOCK_PUMP_NO_FLOW);
    CHECK(saved_seq == ack_seq + 1); /* adjacent: nothing between them */
    CHECK(h.s.syncs >= syncs + 2);   /* each was fdatasync'd */

    hub_stop(&h);
    hub_start(&h); /* a restart replays the pair: still cleared */
    CHECK(eng_phase(&h.w.e) != ENG_LOCKOUT);
    CHECK(eng_lock_reason(&h.w.e) == ENG_LOCK_NONE);
    hub_stop(&h);
}

static void test_wrong_reason_ignored(void)
{
    struct hub h;
    hub_new(&h, ENG_LOCK_PUMP_NO_FLOW);
    CHECK(water_ack(&h.w, ENG_LOCK_LEAK_OR_PROBE_OUT) == 0);
    CHECK(water_ack(&h.w, ENG_LOCK_NONE) == 0);
    CHECK(water_ack(&h.w, (enum eng_lock)99) == 0);
    CHECK(locked_out(&h, ENG_LOCK_PUMP_NO_FLOW));
    CHECK(ACKS(h.dir) == 0 && ACK_SAVEDS(h.dir) == 0);
    hub_stop(&h);
}

static void test_not_locked_out_is_noop(void)
{
    struct hub h;
    hub_new(&h, ENG_LOCK_NONE);
    CHECK(eng_phase(&h.w.e) != ENG_LOCKOUT);
    uint32_t before = h.s.next_seq;
    CHECK(water_ack(&h.w, ENG_LOCK_PUMP_NO_FLOW) == 0);
    CHECK(h.s.next_seq == before); /* nothing appended */
    hub_stop(&h);

    struct water fresh = {0}; /* engine never started */
    CHECK(water_ack(&fresh, ENG_LOCK_PUMP_NO_FLOW) == 0);
}

/* ---------------------------------------------------------------- the first record (ACK) fails */

/* write() of the ACK fails: error returned, still locked out, nothing on disk. Once writes work
 * again, a repeated ACK goes through. */
static void test_ack_write_failure_keeps_lockout(void)
{
    struct hub h;
    hub_new(&h, ENG_LOCK_PUMP_TIMEOUT);
    struct rlimit old, lim;
    CHECK(getrlimit(RLIMIT_FSIZE, &old) == 0);
    lim = old;
    lim.rlim_cur = (rlim_t)h.s.size; /* no room for one more record */
    signal(SIGXFSZ, SIG_IGN);
    CHECK(setrlimit(RLIMIT_FSIZE, &lim) == 0);
    int rc = water_ack(&h.w, ENG_LOCK_PUMP_TIMEOUT);
    CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0);
    signal(SIGXFSZ, SIG_DFL);

    CHECK(rc == EXIT_SYSERR);
    CHECK(locked_out(&h, ENG_LOCK_PUMP_TIMEOUT));
    CHECK(ACKS(h.dir) == 0 && ACK_SAVEDS(h.dir) == 0);

    /* The hub exits on that error. A restart is still locked out. */
    hub_stop(&h);
    hub_start(&h);
    CHECK(locked_out(&h, ENG_LOCK_PUMP_TIMEOUT));
    /* With the disk back, the person acks again. */
    CHECK(water_ack(&h.w, ENG_LOCK_PUMP_TIMEOUT) == 0);
    CHECK(eng_phase(&h.w.e) == ENG_IDLE);
    CHECK(ACKS(h.dir) == 1 && ACK_SAVEDS(h.dir) == 1);
    hub_stop(&h);
}

/* THE REPRODUCED BUG. The ACK's write() reached the file (page cache) but its fdatasync() failed,
 * so its durability was never confirmed: the bytes may or may not be on the medium, and may be
 * read back after a restart. Replay must not treat that ACK as clearing the lockout.
 * Reproduced by capturing the exact record the store wrote (into a pipe, whose fdatasync fails)
 * and then putting those bytes at the end of the real log, as the page cache would have. Before
 * the ACK_SAVED change, the restart below came up NOT locked out. */
static void test_unconfirmed_ack_in_log_keeps_lockout(void)
{
    struct hub h;
    hub_new(&h, ENG_LOCK_PUMP_NO_FLOW);
    uint32_t seq = h.s.next_seq;
    off_t size = h.s.size;
    uint8_t buf[REC_SIZE * 4];
    ssize_t n = 0;
    int rc = ack_with_failing_sync(&h, ENG_LOCK_PUMP_NO_FLOW, buf, sizeof buf, &n);
    CHECK(rc == EXIT_SYSERR);
    CHECK(locked_out(&h, ENG_LOCK_PUMP_NO_FLOW));

    /* Only the ACK was written: water_ack stops at the first failed save. */
    CHECK(n == REC_SIZE);
    struct record r;
    CHECK(n >= REC_SIZE && record_decode(buf, &r) == REC_OK);
    CHECK((r.flags & REC_F_EVENT) && REC_EVENT_KIND(r.flags) == REC_EV_ACK && r.seq == seq);

    /* The hub exits on the error. The written-but-unconfirmed ACK is in the file. */
    h.s.next_seq = seq; /* the store's view must match the real file again before it closes */
    h.s.size = size;
    h.s.unsynced = 0;
    hub_stop(&h);
    char logpath[PATH_MAX + 16];
    snprintf(logpath, sizeof logpath, "%s/%s", h.dir, CFG_LOG_FILE);
    int fd = open(logpath, O_WRONLY);
    CHECK(fd >= 0);
    CHECK(n == REC_SIZE && pwrite(fd, buf, REC_SIZE, size) == REC_SIZE);
    close(fd);
    CHECK(ACKS(h.dir) == 1); /* recovery will see it as a valid record */

    hub_start(&h);
    CHECK(locked_out(&h, ENG_LOCK_PUMP_NO_FLOW)); /* the unconfirmed ACK did not clear it */

    /* An interrupted sequence followed by a complete one: the person acks again; that pair clears. */
    CHECK(water_ack(&h.w, ENG_LOCK_PUMP_NO_FLOW) == 0);
    CHECK(eng_phase(&h.w.e) == ENG_IDLE);
    CHECK(ACKS(h.dir) == 2 && ACK_SAVEDS(h.dir) == 1);
    hub_stop(&h);
    hub_start(&h);
    CHECK(eng_phase(&h.w.e) != ENG_LOCKOUT);
    hub_stop(&h);
}

/* The ACK's fdatasync fails and its bytes never reach the file either: still locked, before and
 * after a restart. */
static void test_ack_sync_failure_keeps_lockout(void)
{
    struct hub h;
    hub_new(&h, ENG_LOCK_ACTUATOR);
    uint32_t seq = h.s.next_seq;
    off_t size = h.s.size;
    uint8_t buf[REC_SIZE * 4];
    ssize_t n = 0;
    CHECK(ack_with_failing_sync(&h, ENG_LOCK_ACTUATOR, buf, sizeof buf, &n) == EXIT_SYSERR);
    CHECK(locked_out(&h, ENG_LOCK_ACTUATOR));
    h.s.next_seq = seq;
    h.s.size = size;
    h.s.unsynced = 0;
    hub_stop(&h);
    hub_start(&h);
    CHECK(locked_out(&h, ENG_LOCK_ACTUATOR));
    CHECK(ACKS(h.dir) == 0);
    hub_stop(&h);
}

/* ---------------------------------------------------------------- the second record (ACK_SAVED) fails */

/* The ACK is saved, then the ACK_SAVED's write() fails: still locked out now and after a
 * restart (the log ends with an ACK and no ACK_SAVED). */
static void test_ack_saved_write_failure_keeps_lockout(void)
{
    struct hub h;
    hub_new(&h, ENG_LOCK_LEVEL_NOT_TRACKING);
    struct rlimit old, lim;
    CHECK(getrlimit(RLIMIT_FSIZE, &old) == 0);
    lim = old;
    lim.rlim_cur = (rlim_t)h.s.size + REC_SIZE; /* room for the ACK only */
    signal(SIGXFSZ, SIG_IGN);
    CHECK(setrlimit(RLIMIT_FSIZE, &lim) == 0);
    int rc = water_ack(&h.w, ENG_LOCK_LEVEL_NOT_TRACKING);
    CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0);
    signal(SIGXFSZ, SIG_DFL);

    CHECK(rc == EXIT_SYSERR);
    CHECK(locked_out(&h, ENG_LOCK_LEVEL_NOT_TRACKING));
    CHECK(ACKS(h.dir) == 1 && ACK_SAVEDS(h.dir) == 0); /* the ACK is durable, its proof is not */
    hub_stop(&h);
    hub_start(&h);
    CHECK(locked_out(&h, ENG_LOCK_LEVEL_NOT_TRACKING));
    hub_stop(&h);
}

/* (An ACK_SAVED whose write succeeded but whose fdatasync failed, read back after a restart, is
 * accepted and clears the lockout: its ACK was already confirmed durable. That replay is tested in
 * test_recovery.c, test_ack_clears_only_after_ack_saved_is_saved.) */

int main(void)
{
    if (!mkdtemp(root)) {
        perror("mkdtemp");
        return 2;
    }
    RUN(test_ack_clears_and_survives_restart);
    RUN(test_wrong_reason_ignored);
    RUN(test_not_locked_out_is_noop);
    RUN(test_ack_write_failure_keeps_lockout);
    RUN(test_unconfirmed_ack_in_log_keeps_lockout);
    RUN(test_ack_sync_failure_keeps_lockout);
    RUN(test_ack_saved_write_failure_keeps_lockout);
    char cmd[PATH_MAX + 16];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", root);
    return unit_done("test_water_ack");
}
