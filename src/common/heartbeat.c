#include "common/heartbeat.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "common/config.h"

#define MS 1000000ULL

int hb_init(struct hb *hb, int fd)
{
    hb->fd = -1;
    hb->beaten = false;
    hb->last_ns = 0;
    if (fd == -1)
        return 0;
    if (fd < 0)
        return -1;
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || (fl & O_ACCMODE) == O_RDONLY) /* closed, or the pipe's read end */
        return -1;
    if (!(fl & O_NONBLOCK) && fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
        return -1;

    struct sigaction sa;
    if (sigaction(SIGPIPE, NULL, &sa) == 0 && sa.sa_handler != SIG_IGN)
        fprintf(stderr, "heartbeat: SIGPIPE is not ignored: if the reader goes away, the next "
                        "heartbeat kills this process\n");
    hb->fd = fd;
    return 0;
}

void hb_beat(struct hb *hb, uint64_t now_ns, const char *fmt, ...)
{
    if (hb->fd < 0)
        return;
    if (hb->beaten && now_ns - hb->last_ns < CFG_HEARTBEAT_PERIOD_MS * MS)
        return;
    hb->beaten = true;
    hb->last_ns = now_ns;

    char line[HB_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap); /* room left for the newline */
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n > sizeof line - 2)
        n = (int)(sizeof line - 2); /* cut short */
    line[n++] = '\n';
    /* O_NONBLOCK (hb_init): this never waits for the reader. A full pipe means the supervisor
     * is behind, not gone: skip this beat and try again next period. */
    if (write(hb->fd, line, (size_t)n) < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
        errno != EINTR) {
        /* EPIPE (the supervisor closed its end), EBADF, ...: report once and stop for good. */
        fprintf(stderr, "heartbeat: fd %d: %s; heartbeat off\n", hb->fd, strerror(errno));
        hb->fd = -1;
    }
}

bool hb_on(const struct hb *hb)
{
    return hb->fd >= 0;
}
