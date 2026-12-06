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
#include <unistd.h>

#include "common/config.h"
#include "common/exitcodes.h"
#include "common/paths.h"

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

    bool stop = false;
    int rc = EXIT_OK;
    while (!stop) {
        struct pollfd pfd[2] = {{.fd = sig, .events = POLLIN}, {.fd = lfd, .events = POLLIN}};
        if (poll(pfd, 2, 1000) < 0) {
            if (errno == EINTR)
                continue;
            perror("plantweb: poll");
            rc = EXIT_SYSERR;
            break;
        }
        if (pfd[0].revents & POLLIN)
            stop = true;
        if (pfd[1].revents & POLLIN) {
            int c = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (c >= 0)
                close(c); /* nothing is served yet */
        }
    }
    close(lfd);
    close(sig);
    fprintf(stderr, "plantweb: exit %d\n", rc);
    return rc;
}
