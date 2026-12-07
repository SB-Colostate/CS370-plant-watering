/* hub: receives sampler datagrams and appends them to the log (mechanism D), and lockout
 * acknowledgements (MSG_ACK) from plantctl, accepted only from the hub's own uid.
 * Recovery runs in store_open at startup; fsync follows the store's batch policy.
 * The watering engine is attached through water.h, and through it pumpd, the separate process that
 * alone switches the relay: the hub never opens the relay itself. */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "common/config.h"
#include "common/exitcodes.h"
#include "common/heartbeat.h"
#include "common/msg.h"
#include "common/paths.h"
#include "hub/water.h"
#include "store/store.h"

static volatile sig_atomic_t stop;
static void on_signal(int sig) { (void)sig; stop = 1; }

/* ms until the next heartbeat is due (rounded up), or -1 if heartbeats are off. */
static int hb_due_ms(const struct hb *hb, uint64_t now)
{
    if (!hb_on(hb))
        return -1;
    if (!hb->beaten)
        return 0;
    uint64_t due = hb->last_ns + (uint64_t)CFG_HEARTBEAT_PERIOD_MS * 1000000u;
    return now >= due ? 0 : (int)((due - now + 999999u) / 1000000u);
}

/* One status line (docs/pumpd.md "Heartbeat"): counters since start, and the engine's phase,
 * or phase=none while the engine isn't running. */
static void beat(struct hb *hb, uint64_t now, const struct water *w, const struct store *s,
                 unsigned long received, unsigned long rejected)
{
    hb_beat(hb, now, "hub pid=%ld received=%lu rejected=%lu records=%u syncs=%llu max_sync_us=%llu phase=%s",
            (long)getpid(), received, rejected, s->next_seq, (unsigned long long)s->syncs,
            (unsigned long long)s->max_sync_us,
            w->engine_ready ? eng_phase_name(eng_phase(&w->e)) : "none");
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static int msg_valid(const struct plant_msg *m)
{
    return m->magic == MSG_MAGIC && m->version == MSG_VERSION && m->type == MSG_SAMPLE &&
           m->pad0 == 0 && m->pad1 == 0 &&
           (m->sensor_id == SENSOR_SOIL || m->sensor_id == SENSOR_LEVEL) &&
           (m->flags & ~MSG_F_NO_ECHO) == 0;
}

static int append_event(struct store *s, unsigned kind, int32_t value)
{
    struct record r = {
        .sensor_id = SENSOR_SYSTEM,
        .flags = REC_EVENT_FLAGS(kind),
        .mono_ns = mono_ns(),
        .wall_s = (int64_t)time(NULL),
        .value = value,
    };
    return store_append(s, &r, 0);
}

static int bind_socket(const char *path)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    int n = snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    if (n < 0 || (size_t)n >= sizeof a.sun_path) {
        fprintf(stderr, "hub: socket path too long for sun_path: %s\n", path);
        return -1;
    }
    /* Remove a stale socket from a previous run, but never some other kind of file. */
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            fprintf(stderr, "hub: %s exists and is not a socket\n", path);
            return -1;
        }
        unlink(path);
    }
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        perror("hub: socket");
        return -1;
    }
    /* Every datagram carries its sender's credentials (SCM_CREDENTIALS), so an ACK can be
     * checked; senders need no change. The socket is created 0600 (owner only): umask is
     * process-wide, so it is changed only around bind(). */
    int on = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &on, sizeof on) < 0) {
        perror("hub: SO_PASSCRED");
        close(fd);
        return -1;
    }
    mode_t old_mask = umask(0177);
    int brc = bind(fd, (struct sockaddr *)&a, sizeof a);
    umask(old_mask);
    if (brc < 0) {
        fprintf(stderr, "hub: bind %s: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

/* An MSG_ACK datagram (same length, magic and version as a sample): checks its sender and fields,
 * then hands it to water_ack(), which is the authority on whether it applies (the lockout and its
 * reason at that moment). Anything rejected here changes nothing and is logged (rate-limited).
 * Returns water_ack()'s result: 0, or nonzero if a save failed (the hub then exits). */
static int handle_ack(struct water *w, const struct plant_msg *m, struct msghdr *mh,
                      unsigned long *ack_rejected)
{
    const struct ucred *cred = NULL;
    if (!(mh->msg_flags & MSG_CTRUNC))
        for (struct cmsghdr *c = CMSG_FIRSTHDR(mh); c; c = CMSG_NXTHDR(mh, c))
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS &&
                c->cmsg_len == CMSG_LEN(sizeof(struct ucred)))
                cred = (const struct ucred *)CMSG_DATA(c);
    const char *why = NULL;
    if (!cred)
        why = "no sender credentials";
    else if (cred->uid != geteuid())
        why = "sender is not the hub's user";
    else if (m->sensor_id != SENSOR_SYSTEM || m->flags != 0 || m->pad0 != 0 || m->pad1 != 0 ||
             m->sampler_seq != 0)
        why = "malformed";
    else if (m->value < ENG_LOCK_PUMP_NO_FLOW || m->value > ENG_LOCK_TOO_MANY_INCONCLUSIVE)
        why = "unknown lockout reason";
    if (why) {
        if ((*ack_rejected)++ % 60 == 0)
            fprintf(stderr, "hub: ACK rejected (%s; uid %ld pid %ld), acks_rejected=%lu\n", why,
                    cred ? (long)cred->uid : -1L, cred ? (long)cred->pid : -1L, *ack_rejected);
        return EXIT_OK;
    }
    fprintf(stderr, "hub: ACK of %s from pid %ld\n", eng_lock_name((enum eng_lock)m->value),
            (long)cred->pid);
    return water_ack(w, (enum eng_lock)m->value);
}

int main(int argc, char **argv)
{
    char dir[PATH_MAX] = "", sock_path[PATH_MAX];
    int opt, test_timings = 0, hb_fd = -1;
    /* --heartbeat-fd N: the same flag as pumpd's, so the supervisor treats every child alike. */
    static const struct option longopts[] = {{"heartbeat-fd", required_argument, NULL, 'H'},
                                             {NULL, 0, NULL, 0}};
    while ((opt = getopt_long(argc, argv, "d:t", longopts, NULL)) != -1) {
        switch (opt) {
        case 'd': snprintf(dir, sizeof dir, "%s", optarg); break;
        case 't': test_timings = 1; break; /* short engine timings, for tests only */
        case 'H': {
            char *end;
            errno = 0;
            long v = strtol(optarg, &end, 10);
            if (errno || end == optarg || *end || v < 3 || v > INT_MAX || fcntl((int)v, F_GETFD) < 0) {
                fprintf(stderr, "hub: --heartbeat-fd must be an open fd >= 3\n");
                return EXIT_USAGE;
            }
            hb_fd = (int)v;
            break;
        }
        default:
            fprintf(stderr, "usage: hub [-d datadir] [-t] [--heartbeat-fd N]\n");
            return EXIT_USAGE;
        }
    }
    if (!dir[0] && default_data_dir(dir, sizeof dir) < 0) {
        fprintf(stderr, "hub: $HOME unset; pass -d datadir\n");
        return EXIT_USAGE;
    }
    if (snprintf(sock_path, sizeof sock_path, "%s/%s", dir, CFG_SOCK_FILE) >= (int)sizeof sock_path)
        return EXIT_USAGE;

    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    /* A heartbeat write to a pipe whose reader is gone must fail with EPIPE, not kill the hub. */
    struct sigaction ign = {.sa_handler = SIG_IGN};
    sigaction(SIGPIPE, &ign, NULL);
    struct hb hb; /* nothing is written until the main loop: see "FIRST heartbeat" below */
    if (hb_init(&hb, hb_fd) < 0) {
        fprintf(stderr, "hub: --heartbeat-fd %d: not usable\n", hb_fd);
        return EXIT_USAGE;
    }

    /* No relay here: pumpd switches it OFF when it starts, and again whenever a hub's link drops. */
    struct water w = {0};
    water_init(&w, dir);

    struct store s = {0};
    struct store_recovery rec;
    int rc = store_open(&s, dir, &rec);
    if (rc != 0) {
        water_close(&w);
        return rc;
    }
    fprintf(stderr, "hub: log %s/%s: %u valid records, dropped %llu bytes%s; next seq %u\n", dir,
            CFG_LOG_FILE, rec.records, (unsigned long long)rec.dropped_bytes,
            rec.created ? " (new file)" : "", s.next_seq);

    if ((rc = water_open(&w, &s, dir, test_timings)) != 0) {
        water_close(&w);
        store_close(&s);
        return rc;
    }

    int sock = bind_socket(sock_path);
    if (sock < 0) {
        water_close(&w);
        store_close(&s);
        return EXIT_SYSERR;
    }

    uint32_t cur_pid = 0, expect_seq = 0;
    unsigned long received = 0, rejected = 0, acks = 0, ack_rejected = 0;
    unsigned long passes = 0; /* loop passes: shows on exit that the loop never spun */
    rc = EXIT_OK;
    while (!stop && rc == EXIT_OK) {
        /* The FIRST heartbeat means "ready": it is only written here, after store_open, the log
         * replay (water_open) and the bind of hub.sock, and before the first poll, so it isn't
         * held back by datagrams that queued while the log was replayed. A supervisor can use
         * "no first heartbeat yet" as "still starting" (a long replay on the Pi 3). */
        beat(&hb, mono_ns(), &w, &s, received, rejected);
        int due = store_sync_due_ms(&s);
        int timeout = (due < 0 || due > 1000) ? 1000 : due;
        int hb_due = hb_due_ms(&hb, mono_ns());
        if (hb_due >= 0 && hb_due < timeout)
            timeout = hb_due; /* so a beat is never a whole loop late */
        /* Wake at the engine's next deadline (a sensor going stale, a timeout), not up to 1 s
         * after it, and when the pumpd link has something due (ALIVE every 500 ms, reconnect).
         * Each engine deadline is later than the engine's time, and each link deadline later than
         * the link's last action, so this cannot busy-loop. */
        int wake = water_wake_ms(&w);
        if (wake >= 0 && wake < timeout)
            timeout = wake;
        passes++;
        /* pumpd's messages are read by water_tick(); polling its socket only wakes us for them. */
        int pump_fd = water_pump_fd(&w);
        struct pollfd pfd[2] = {{.fd = sock, .events = POLLIN}, {.fd = pump_fd, .events = POLLIN}};
        int pr = poll(pfd, pump_fd >= 0 ? 2 : 1, timeout);
        if (pr < 0 && errno != EINTR) {
            perror("hub: poll");
            rc = EXIT_SYSERR;
            break;
        }
        for (;;) {
            struct plant_msg m;
            union {
                struct cmsghdr align;
                char buf[CMSG_SPACE(sizeof(struct ucred))];
            } ctl;
            struct iovec iov = {.iov_base = &m, .iov_len = sizeof m};
            struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl.buf,
                                .msg_controllen = sizeof ctl.buf};
            /* As the former recv(): MSG_TRUNC makes n the datagram's real length. */
            ssize_t n = recvmsg(sock, &mh, MSG_DONTWAIT | MSG_TRUNC);
            if (n < 0) {
                if (errno != EAGAIN && errno != EINTR) {
                    perror("hub: recv");
                    rc = EXIT_SYSERR;
                }
                break;
            }
            /* An ACK never reaches the sampler bookkeeping below (no restart, no gap). */
            if (n == (ssize_t)sizeof m && m.magic == MSG_MAGIC && m.version == MSG_VERSION &&
                m.type == MSG_ACK) {
                acks++;
                if ((rc = handle_ack(&w, &m, &mh, &ack_rejected)) != EXIT_OK)
                    break;
                continue;
            }
            if (n != (ssize_t)sizeof m || !msg_valid(&m)) {
                if (rejected++ % 60 == 0)
                    fprintf(stderr, "hub: rejected datagram (len %zd), rejected=%lu\n", n, rejected);
                continue;
            }
            received++;
            if (m.sampler_pid != cur_pid) {
                cur_pid = m.sampler_pid;
                expect_seq = m.sampler_seq;
                rc = append_event(&s, REC_EV_SAMPLER_RESTART, (int32_t)cur_pid);
            } else if (m.sampler_seq != expect_seq) {
                uint32_t missed = m.sampler_seq - expect_seq;
                fprintf(stderr, "hub: sampler %u gap: %u datagrams missed\n", cur_pid, missed);
                rc = append_event(&s, REC_EV_GAP, (int32_t)missed);
            }
            expect_seq = m.sampler_seq + 1;
            if (rc != EXIT_OK)
                break;
            struct record r = {
                .sensor_id = m.sensor_id,
                .flags = (uint8_t)(m.flags & MSG_F_NO_ECHO),
                .mono_ns = m.mono_ns,
                .wall_s = (int64_t)time(NULL),
                .value = m.value,
            };
            if ((rc = store_append(&s, &r, 0)) != EXIT_OK)
                break;
            if ((rc = water_on_sample(&w, &r)) != EXIT_OK)
                break;
        }
        if (rc == EXIT_OK)
            rc = water_tick(&w);
        if (rc == EXIT_OK)
            rc = store_maybe_sync(&s);
    }

    int wrc = water_close(&w);
    if (rc == EXIT_OK)
        rc = wrc;
    int crc = store_close(&s);
    close(sock);
    unlink(sock_path);
    fprintf(stderr, "hub: exit %d (received=%lu rejected=%lu acks=%lu acks_rejected=%lu syncs=%llu "
                    "max_sync_us=%llu passes=%lu)\n",
            rc ? rc : crc, received, rejected, acks, ack_rejected, (unsigned long long)s.syncs,
            (unsigned long long)s.max_sync_us, passes);
    return rc ? rc : crc;
}
