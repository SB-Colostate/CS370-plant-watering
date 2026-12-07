/* Is a child's Unix socket ready? Answered from /proc/net/unix, which lists every bound Unix
 * socket with its exact bound path, its type and whether it is listening. Nothing connects to
 * the socket: pumpd accepts one connection at a time, and a probe would take that slot and show
 * up in its reject count. A socket file left behind by an earlier run has no entry, so it never
 * counts as ready. Linux only. */
#ifndef PLANT_SOCKREADY_H
#define PLANT_SOCKREADY_H

#include <stdbool.h>
#include <stdio.h>

/* true if a socket bound to exactly `path` is listed in f (text in /proc/net/unix format). With
 * need_listen it must also be listening (stream/seqpacket); a datagram socket only needs to be
 * bound. Connections accepted from a listening socket carry its path too; they aren't listening,
 * so they never satisfy need_listen. */
bool sock_ready_in(FILE *f, const char *path, bool need_listen);

/* sock_ready_in() on /proc/net/unix. false if it can't be read. */
bool sock_ready(const char *path, bool need_listen);

#endif
