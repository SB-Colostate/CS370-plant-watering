/* Test helper: a misbehaving HTTP client for plantweb (tests/it_plantweb.sh).
 *   webpoke PORT idle MS   connect to 127.0.0.1:PORT, send nothing, and wait up to MS for the
 *                          server to close the connection
 *   webpoke PORT big N     send N bytes with no end of headers, then wait up to 10 s for the close
 * Prints one line: "closed after T ms, reply B bytes" or "still open after T ms, reply B bytes".
 * Exit 0, or 1 if it could not connect. */
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static long long ms_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(int argc, char **argv)
{
    if (argc != 4 || (strcmp(argv[2], "idle") != 0 && strcmp(argv[2], "big") != 0)) {
        fprintf(stderr, "usage: webpoke PORT idle MS | webpoke PORT big N\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    long arg = atol(argv[3]);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)atoi(argv[1])),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        perror("webpoke: connect");
        return 1;
    }
    long long t0 = ms_now(), wait_ms = arg;
    if (strcmp(argv[2], "big") == 0) {
        static char chunk[1024];
        memset(chunk, 'a', sizeof chunk);
        for (long left = arg; left > 0;) {
            ssize_t n = send(fd, chunk, left < (long)sizeof chunk ? (size_t)left : sizeof chunk, 0);
            if (n <= 0)
                break; /* the server closed it: that is what is being tested */
            left -= n;
        }
        wait_ms = 10000;
    }
    long long reply = 0;
    int closed = 0;
    for (;;) {
        long long left = t0 + wait_ms - ms_now();
        if (left <= 0)
            break;
        struct pollfd p = {.fd = fd, .events = POLLIN};
        if (poll(&p, 1, (int)left) <= 0)
            continue;
        char buf[4096];
        ssize_t n = recv(fd, buf, sizeof buf, 0);
        if (n > 0) {
            reply += n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        closed = 1; /* EOF or reset */
        break;
    }
    printf("%s after %lld ms, reply %lld bytes\n", closed ? "closed" : "still open", ms_now() - t0,
           reply);
    close(fd);
    return 0;
}
