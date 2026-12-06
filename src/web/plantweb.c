/* plantweb: a read-only status page for the plant, served over HTTP on the LAN
 * (docs/plantweb.md).
 *
 * READ-ONLY: it only reads the data dir. It never writes anything there and never talks to the
 * hub or pumpd; lockouts are still cleared with `plantctl ack` only.
 *
 * usage: plantweb [-d DIR] [-p PORT] [--heartbeat-fd N]
 * --heartbeat-fd N: one status line a second to fd N for the supervisor, the first one as soon as
 * it is listening (common/heartbeat.h).
 * Exit: 0 after SIGTERM/SIGINT, EXIT_USAGE for bad arguments, EXIT_SYSERR if it can't listen. */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "common/config.h"
#include "common/exitcodes.h"
#include "common/heartbeat.h"
#include "common/paths.h"
#include "store/store.h"
#include "web/webstate.h"

/* One connection. A client sends one request, gets one reply and is closed (Connection: close).
 * Everything is non-blocking in one poll() loop, so no client can stall the others. */
#define RESP_MAX 32768 /* the whole reply, headers included; the page is far smaller */

struct client {
    int fd;              /* -1: free slot */
    int64_t deadline_ms; /* accepted + CFG_WEB_CLIENT_TIMEOUT_MS: dropped if not done by then */
    char req[CFG_WEB_REQ_MAX];
    size_t req_len;
    char out[RESP_MAX]; /* the reply */
    size_t out_len;     /* > 0: the request is complete and the reply is being sent */
    size_t out_off;     /* bytes of out already sent */
};

static struct client clients[CFG_WEB_MAX_CLIENTS];
static struct webstate ws; /* what the log says, read incrementally */
static unsigned nclients;

/* Counters, for the heartbeat. */
static struct {
    unsigned long accepted, requests, pages, not_found, dropped;
} st;

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Closes a client. dropped: it timed out, sent too much or broke off (counted). */
static void client_close(struct client *c, bool dropped)
{
    close(c->fd);
    c->fd = -1;
    nclients--;
    if (dropped)
        st.dropped++;
}

/* The request is complete once the blank line after its headers has arrived. */
static bool request_complete(const struct client *c)
{
    return memmem(c->req, c->req_len, "\r\n\r\n", 4) || memmem(c->req, c->req_len, "\n\n", 2);
}

/* Accepts as many waiting connections as there are free slots. */
static void accept_all(int lfd, int64_t now)
{
    while (nclients < CFG_WEB_MAX_CLIENTS) {
        int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                fprintf(stderr, "plantweb: accept: %s\n", strerror(errno));
            return;
        }
        struct client *c = clients;
        while (c->fd >= 0)
            c++; /* there is a free slot: nclients < CFG_WEB_MAX_CLIENTS */
        c->fd = fd;
        c->deadline_ms = now + CFG_WEB_CLIENT_TIMEOUT_MS;
        c->req_len = c->out_len = c->out_off = 0;
        nclients++;
        st.accepted++;
    }
}

/* "412 raw, 3.2 s ago" for a sensor record, from CLOCK_MONOTONIC like plantctl status. */
static void fmt_reading(const struct record *r, bool have, char *out, size_t n)
{
    if (!have) {
        snprintf(out, n, "no samples");
        return;
    }
    char val[32];
    if (r->sensor_id == SENSOR_LEVEL && (r->flags & REC_F_NO_ECHO))
        snprintf(val, sizeof val, "no echo");
    else if (r->sensor_id == SENSOR_LEVEL)
        snprintf(val, sizeof val, "%d.%d cm", r->value / 10, r->value % 10);
    else
        snprintf(val, sizeof val, "%d raw", r->value);
    uint64_t now = web_mono_ns();
    if (r->mono_ns > now)
        snprintf(out, n, "%s, from an earlier boot", val);
    else
        snprintf(out, n, "%s, %.1f s ago", val, (double)(now - r->mono_ns) / 1e9);
}

/* The page itself (no headers). Returns its length, or 0 if it didn't fit in n bytes.
 * Plain text for now. */
static size_t render_page(char *out, size_t n)
{
    webstate_read(&ws, CFG_WEB_READ_CHUNK);
    int hub = store_locked(ws.dir);
    struct web_engine en;
    webstate_engine(&ws, hub, &en);
    char soil[64], level[64];
    fmt_reading(&ws.soil, ws.have_soil, soil, sizeof soil);
    fmt_reading(&ws.level, ws.have_level, level, sizeof level);
    int len = snprintf(
        out, n,
        "<!DOCTYPE html>\n<html lang=\"en\"><head><meta charset=\"utf-8\"><title>Plant</title></head>"
        "<body><pre>\nlog: %s, %u of %u records read%s\nhub: %s\nsoil: %s\ntank: %s\n"
        "phase: %s\nblocks: 0x%02x%s\nlockout: %s%s\n</pre></body></html>\n",
        ws.fd >= 0 ? "open" : "none yet", ws.next, ws.total, webstate_caught_up(&ws) ? "" : " (reading)",
        hub == 1 ? "running" : hub == 0 ? "not running" : "unknown", soil, level,
        ws.have_phase ? eng_phase_name((enum eng_phase)ws.phase.value) : "not logged since START",
        ws.have_blocks ? (unsigned)ws.blocks.value : 0u, ws.have_blocks ? "" : " (not logged since START)",
        en.unknown ? "unknown" : en.locked ? eng_lock_name(en.why) : "none",
        en.in_progress ? " (watering in progress)" : "");
    return len > 0 && (size_t)len < n ? (size_t)len : 0;
}

/* Builds the reply to a complete request in c->out: the page for GET /, 404 for anything else
 * (any other path or method). A page that doesn't fit is a 500. */
static void build_reply(struct client *c)
{
    static const char *const hdr = "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                                   "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    enum { HDR_ROOM = 256 };
    const char *status = "404 Not Found", *type = "text/plain; charset=utf-8", *body = "not found\n";
    size_t blen = strlen(body);
    st.requests++;
    if (c->req_len >= 6 && memcmp(c->req, "GET / ", 6) == 0) {
        blen = render_page(c->out + HDR_ROOM, sizeof c->out - HDR_ROOM);
        if (blen > 0) {
            status = "200 OK", type = "text/html; charset=utf-8", body = NULL;
            st.pages++;
        } else {
            status = "500 Internal Server Error", body = "page too big\n", blen = strlen(body);
        }
    } else {
        st.not_found++;
    }
    int h = snprintf(c->out, HDR_ROOM, hdr, status, type, blen); /* always fits HDR_ROOM */
    if (body)
        memcpy(c->out + h, body, blen);
    else
        memmove(c->out + h, c->out + HDR_ROOM, blen);
    c->out_len = (size_t)h + blen;
    c->out_off = 0;
}

/* Sends as much of the reply as the socket takes; closes the client once all of it is sent. */
static void client_write(struct client *c)
{
    while (c->out_off < c->out_len) {
        ssize_t n = send(c->fd, c->out + c->out_off, c->out_len - c->out_off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                client_close(c, true);
            return;
        }
        c->out_off += (size_t)n;
    }
    client_close(c, false);
}

/* Reads what the client has sent. A request longer than CFG_WEB_REQ_MAX, or a client that
 * closes or fails before finishing it, is dropped without a reply. */
static void client_read(struct client *c)
{
    for (;;) {
        ssize_t n = recv(c->fd, c->req + c->req_len, sizeof c->req - c->req_len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                client_close(c, true);
            return;
        }
        if (n == 0) {
            client_close(c, true);
            return;
        }
        c->req_len += (size_t)n;
        if (request_complete(c)) {
            build_reply(c);
            client_write(c);
            return;
        }
        if (c->req_len == sizeof c->req) {
            client_close(c, true);
            return;
        }
    }
}

/* One heartbeat line (at most one a second; hb_beat decides). */
static void beat(struct hb *hb)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    hb_beat(hb, (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec,
            "plantweb pid=%ld records=%u clients=%u accepted=%lu requests=%lu pages=%lu not_found=%lu "
            "dropped=%lu",
            (long)getpid(), ws.next, nclients, st.accepted, st.requests, st.pages, st.not_found,
            st.dropped);
}

/* ms until the next heartbeat is due (rounded up), or -1 if heartbeats are off. */
static int hb_due_ms(const struct hb *hb)
{
    if (!hb_on(hb))
        return -1;
    if (!hb->beaten)
        return 0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
    uint64_t due = hb->last_ns + (uint64_t)CFG_HEARTBEAT_PERIOD_MS * 1000000u;
    return now >= due ? 0 : (int)((due - now + 999999u) / 1000000u);
}

static void usage(void)
{
    fprintf(stderr, "usage: plantweb [-d DIR] [-p PORT] [--heartbeat-fd N]   (default port %d)\n",
            CFG_WEB_PORT);
}

/* SIGTERM and SIGINT arrive on a signalfd, so poll() sees them with no race. */
static int signal_fd(void)
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    if (sigprocmask(SIG_BLOCK, &set, NULL) < 0)
        return -1;
    return signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
}

/* A non-blocking, close-on-exec IPv4 TCP socket listening on every interface. */
static int listen_on(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int one = 1; /* a restart right after a kill must not wait for TIME_WAIT to end */
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                            .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0 ||
        bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 16) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

int main(int argc, char **argv)
{
    char dir[PATH_MAX] = "";
    int opt, port = CFG_WEB_PORT, hb_fd = -1;
    /* --heartbeat-fd N: the same flag as the other daemons'. */
    static const struct option longopts[] = {{"heartbeat-fd", required_argument, NULL, 'H'},
                                             {NULL, 0, NULL, 0}};
    while ((opt = getopt_long(argc, argv, "d:p:", longopts, NULL)) != -1) {
        switch (opt) {
        case 'd':
            if (snprintf(dir, sizeof dir, "%s", optarg) >= (int)sizeof dir) {
                fprintf(stderr, "plantweb: data dir path too long\n");
                return EXIT_USAGE;
            }
            break;
        case 'p': {
            char *end;
            errno = 0;
            long v = strtol(optarg, &end, 10);
            if (errno || end == optarg || *end || v < 1 || v > 65535) {
                fprintf(stderr, "plantweb: bad port '%s' (1..65535)\n", optarg);
                return EXIT_USAGE;
            }
            port = (int)v;
            break;
        }
        case 'H': {
            char *end;
            errno = 0;
            long v = strtol(optarg, &end, 10);
            if (errno || end == optarg || *end || v < 3 || v > INT_MAX || fcntl((int)v, F_GETFD) < 0) {
                fprintf(stderr, "plantweb: --heartbeat-fd must be an open fd >= 3\n");
                return EXIT_USAGE;
            }
            hb_fd = (int)v;
            break;
        }
        default: usage(); return EXIT_USAGE;
        }
    }
    if (optind != argc) {
        usage();
        return EXIT_USAGE;
    }
    if (!dir[0] && default_data_dir(dir, sizeof dir) < 0) {
        fprintf(stderr, "plantweb: $HOME unset; pass -d DIR\n");
        return EXIT_USAGE;
    }

    /* A write to a client that has gone away must fail with EPIPE, not kill us. */
    struct sigaction ign = {.sa_handler = SIG_IGN};
    sigaction(SIGPIPE, &ign, NULL);
    struct hb hb;
    if (hb_init(&hb, hb_fd) < 0) {
        fprintf(stderr, "plantweb: --heartbeat-fd %d: not usable\n", hb_fd);
        return EXIT_USAGE;
    }
    int sig = signal_fd();
    if (sig < 0) {
        perror("plantweb: signalfd");
        return EXIT_SYSERR;
    }
    int lfd = listen_on(port);
    if (lfd < 0) {
        fprintf(stderr, "plantweb: listen on port %d: %s\n", port, strerror(errno));
        close(sig);
        return EXIT_SYSERR;
    }
    fprintf(stderr, "plantweb: pid %ld, data dir %s, listening on port %d (read-only)\n",
            (long)getpid(), dir, port);

    for (unsigned i = 0; i < CFG_WEB_MAX_CLIENTS; i++)
        clients[i].fd = -1;
    webstate_init(&ws, dir);
    bool stop = false;
    int rc = EXIT_OK;
    while (!stop) {
        /* Beat on every pass (the first one now that it is listening), and wake up for the next
         * beat, the earliest client deadline, and at least once a second. */
        /* New log records, at most CFG_WEB_READ_CHUNK a pass; while catching up, don't sleep. */
        webstate_read(&ws, CFG_WEB_READ_CHUNK);
        beat(&hb);
        int64_t now = now_ms();
        int timeout = webstate_caught_up(&ws) ? 1000 : 0, hb_due = hb_due_ms(&hb);
        if (hb_due >= 0 && hb_due < timeout)
            timeout = hb_due;
        struct pollfd pfd[2 + CFG_WEB_MAX_CLIENTS];
        struct client *who[2 + CFG_WEB_MAX_CLIENTS];
        nfds_t n = 0;
        pfd[n++] = (struct pollfd){.fd = sig, .events = POLLIN};
        /* With every slot taken, new connections wait in the backlog until one frees up. */
        pfd[n++] = (struct pollfd){.fd = nclients < CFG_WEB_MAX_CLIENTS ? lfd : -1, .events = POLLIN};
        for (unsigned i = 0; i < CFG_WEB_MAX_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (c->fd < 0)
                continue;
            int64_t left = c->deadline_ms - now;
            if (left < timeout)
                timeout = left < 0 ? 0 : (int)left;
            who[n] = c;
            pfd[n++] = (struct pollfd){.fd = c->fd, .events = c->out_len ? POLLOUT : POLLIN};
        }
        if (poll(pfd, n, timeout) < 0) {
            if (errno == EINTR)
                continue;
            perror("plantweb: poll");
            rc = EXIT_SYSERR;
            break;
        }
        now = now_ms();
        if (pfd[0].revents & POLLIN)
            stop = true;
        for (nfds_t i = 2; i < n; i++)
            if (pfd[i].revents) {
                if (who[i]->out_len)
                    client_write(who[i]);
                else
                    client_read(who[i]);
            }
        for (unsigned i = 0; i < CFG_WEB_MAX_CLIENTS; i++)
            if (clients[i].fd >= 0 && now >= clients[i].deadline_ms)
                client_close(&clients[i], true);
        if (pfd[1].revents & POLLIN)
            accept_all(lfd, now);
    }
    for (unsigned i = 0; i < CFG_WEB_MAX_CLIENTS; i++)
        if (clients[i].fd >= 0)
            client_close(&clients[i], false);
    fprintf(stderr, "plantweb: accepted=%lu requests=%lu pages=%lu not_found=%lu dropped=%lu\n",
            st.accepted, st.requests, st.pages, st.not_found, st.dropped);
    webstate_close(&ws);
    close(lfd);
    close(sig);
    fprintf(stderr, "plantweb: exit %d\n", rc);
    return rc;
}
