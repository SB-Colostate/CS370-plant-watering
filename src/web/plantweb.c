/* plantweb: a read-only status page for the plant, served over HTTP on the LAN
 * (docs/plantweb.md).
 *
 * READ-ONLY: it only reads the data dir. It never writes anything there and never talks to the
 * hub or pumpd; lockouts are still cleared with `plantctl ack` only.
 *
 * usage: plantweb [-d DIR] [-p PORT]
 * Exit: 0 after SIGTERM/SIGINT, EXIT_USAGE for bad arguments, EXIT_SYSERR if it can't listen. */
#include <errno.h>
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
#include "common/paths.h"

/* One connection. A client sends one request, gets one reply and is closed (Connection: close).
 * Everything is non-blocking in one poll() loop, so no client can stall the others. */
struct client {
    int fd;              /* -1: free slot */
    int64_t deadline_ms; /* accepted + CFG_WEB_CLIENT_TIMEOUT_MS: dropped if not done by then */
    char req[CFG_WEB_REQ_MAX];
    size_t req_len;
};

static struct client clients[CFG_WEB_MAX_CLIENTS];
static unsigned nclients;

/* Counters, for the heartbeat. */
static struct {
    unsigned long accepted, requests, dropped;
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
        c->req_len = 0;
        nclients++;
        st.accepted++;
    }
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
            st.requests++;
            client_close(c, false); /* nothing is served yet */
            return;
        }
        if (c->req_len == sizeof c->req) {
            client_close(c, true);
            return;
        }
    }
}

static void usage(void)
{
    fprintf(stderr, "usage: plantweb [-d DIR] [-p PORT]   (default port %d)\n", CFG_WEB_PORT);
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
    int opt, port = CFG_WEB_PORT;
    static const struct option longopts[] = {{NULL, 0, NULL, 0}};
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
    bool stop = false;
    int rc = EXIT_OK;
    while (!stop) {
        int64_t now = now_ms();
        /* Wake up for the earliest client deadline, and at least once a second. */
        int timeout = 1000;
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
            pfd[n++] = (struct pollfd){.fd = c->fd, .events = POLLIN};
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
            if (pfd[i].revents)
                client_read(who[i]);
        for (unsigned i = 0; i < CFG_WEB_MAX_CLIENTS; i++)
            if (clients[i].fd >= 0 && now >= clients[i].deadline_ms)
                client_close(&clients[i], true);
        if (pfd[1].revents & POLLIN)
            accept_all(lfd, now);
    }
    for (unsigned i = 0; i < CFG_WEB_MAX_CLIENTS; i++)
        if (clients[i].fd >= 0)
            client_close(&clients[i], false);
    fprintf(stderr, "plantweb: accepted=%lu requests=%lu dropped=%lu\n", st.accepted, st.requests,
            st.dropped);
    close(lfd);
    close(sig);
    fprintf(stderr, "plantweb: exit %d\n", rc);
    return rc;
}
