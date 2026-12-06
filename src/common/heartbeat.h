/* Heartbeat: every daemon writes one status line a second to a pipe the supervisor gives it
 * (the way pumpd does with --heartbeat-fd, docs/pumpd.md). The supervisor treats no line for
 * CFG_HEARTBEAT_TIMEOUT_MS as a hung daemon.
 *
 * SIGPIPE: a daemon that uses a heartbeat must ignore SIGPIPE (signal(SIGPIPE, SIG_IGN)) before
 * hb_init. Otherwise, if the supervisor closes the read end, the next write kills the daemon
 * instead of failing with EPIPE. write() on a pipe has no per-call way to avoid the signal
 * (MSG_NOSIGNAL is for send() on sockets), so hb_init prints a warning if SIGPIPE isn't ignored. */
#ifndef PLANT_HEARTBEAT_H
#define PLANT_HEARTBEAT_H

#include <stdbool.h>

struct hb {
    int fd; /* -1: off */
};

/* fd -1 turns the heartbeat off (every hb_beat does nothing) and returns 0. Otherwise fd must be
 * an open fd that can be written (the write end of a pipe). It is set O_NONBLOCK and is not
 * closed by this module. Returns 0, or -1 for a bad fd (the heartbeat is then off). */
int hb_init(struct hb *hb, int fd);

/* true while heartbeats are being written. */
bool hb_on(const struct hb *hb);

#endif
