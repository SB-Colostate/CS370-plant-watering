/* Client side of the hub <-> pumpd socket (owner: Sam). See client.h. */
#include "pumpd/client.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int pumpd_connect_raw(struct pumpd_client *c, const char *dir, char *err, size_t n)
{
    c->fd = -1;
    c->state = 0;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    int len = snprintf(a.sun_path, sizeof a.sun_path, "%s/%s", dir, PUMPD_SOCK_FILE);
    if (len < 0 || (size_t)len >= sizeof a.sun_path) {
        snprintf(err, n, "socket path too long");
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        snprintf(err, n, "socket: %s", strerror(errno));
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        snprintf(err, n, "connect %s: %s", a.sun_path, strerror(errno));
        close(fd);
        return -1;
    }
    c->fd = fd;
    return 0;
}

int pumpd_connect(struct pumpd_client *c, const char *dir, uint32_t pid, int timeout_ms, char *err, size_t n)
{
    if (pumpd_connect_raw(c, dir, err, n) < 0)
        return -1;
    if (pumpd_send(c, PM_HELLO, 0, pid) < 0) {
        snprintf(err, n, "HELLO not sent: %s", strerror(errno));
        pumpd_close(c);
        return -1;
    }
    struct pollfd p = {.fd = c->fd, .events = POLLIN};
    int pr;
    do
        pr = poll(&p, 1, timeout_ms);
    while (pr < 0 && errno == EINTR);
    struct pumpmsg m;
    int r = pr > 0 ? pumpd_recv(c, &m) : 0;
    if (r == 1 && m.type == PM_WELCOME) {
        c->state = m.state;
        return 0;
    }
    if (r == 1 && m.type == PM_REJECT)
        snprintf(err, n, "rejected: %s", pumpmsg_reject_name(m.value));
    else if (r == 1)
        snprintf(err, n, "unexpected %s instead of WELCOME", pumpmsg_type_name(m.type));
    else if (r == 0)
        snprintf(err, n, "no answer to HELLO within %d ms", timeout_ms);
    else
        snprintf(err, n, "connection closed or invalid answer to HELLO");
    pumpd_close(c);
    return -1;
}

int pumpd_send(struct pumpd_client *c, enum pumpmsg_type type, uint32_t seq, uint32_t value)
{
    if (c->fd < 0)
        return -1;
    struct pumpmsg m = pumpmsg_make(type, seq, value);
    ssize_t w;
    do
        w = send(c->fd, &m, sizeof m, MSG_NOSIGNAL | MSG_DONTWAIT);
    while (w < 0 && errno == EINTR);
    return w == (ssize_t)sizeof m ? 0 : -1;
}

int pumpd_recv(struct pumpd_client *c, struct pumpmsg *m)
{
    if (c->fd < 0)
        return -1;
    ssize_t r;
    do
        r = recv(c->fd, m, sizeof *m, MSG_DONTWAIT | MSG_TRUNC);
    while (r < 0 && errno == EINTR);
    if (r < 0)
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
    if (r == 0)
        return -1; /* pumpd closed the connection */
    return pumpmsg_check(m, (size_t)r, 0) == NULL ? 1 : -1;
}

void pumpd_close(struct pumpd_client *c)
{
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
}
