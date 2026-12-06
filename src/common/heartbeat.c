#include "common/heartbeat.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>

int hb_init(struct hb *hb, int fd)
{
    hb->fd = -1;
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

bool hb_on(const struct hb *hb)
{
    return hb->fd >= 0;
}
