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
#include <stdint.h>

/* Longest line written, newline included. Under PIPE_BUF (POSIX: at least 512), so a write to a
 * pipe is all or nothing: the reader never sees half a line. Longer lines are cut short. */
#define HB_LINE_MAX 256

struct hb {
    int fd;           /* -1: off */
    bool beaten;      /* at least one beat has been attempted */
    uint64_t last_ns; /* time of the last attempted beat */
};

/* fd -1 turns the heartbeat off (every hb_beat does nothing) and returns 0. Otherwise fd must be
 * an open fd that can be written (the write end of a pipe). It is set O_NONBLOCK and is not
 * closed by this module. Returns 0, or -1 for a bad fd (the heartbeat is then off). */
int hb_init(struct hb *hb, int fd);

/* Write one line, made from fmt like printf, with a newline added (fmt has none). Does nothing if
 * the heartbeat is off or the last beat was less than CFG_HEARTBEAT_PERIOD_MS ago; the first call
 * always beats. now_ns is the caller's CLOCK_MONOTONIC time (passed in so tests need no sleep).
 * Never blocks: if the pipe is full the beat is skipped. Any other write error prints one line
 * to stderr and turns the heartbeat off (hb_on false). Call it on every pass of the daemon's loop. */
void hb_beat(struct hb *hb, uint64_t now_ns, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* true while heartbeats are being written. */
bool hb_on(const struct hb *hb);

#endif
