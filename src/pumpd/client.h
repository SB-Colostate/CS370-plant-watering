/* Client side of the hub <-> pumpd socket (owner: Sam). Used by the test client now and by the
 * hub later. Every failure is returned, never hidden: the caller treats ANY failure (send, receive,
 * an invalid message, the connection closing) as "pumpd is gone" and stops relying on it. */
#ifndef PLANT_PUMPD_CLIENT_H
#define PLANT_PUMPD_CLIENT_H

#include <stddef.h>
#include <stdint.h>

#include "pumpd/pumpmsg.h"

struct pumpd_client {
    int fd;        /* -1 when not connected */
    uint8_t state; /* enum pump_state from WELCOME */
};

/* Connect to <dir>/PUMPD_SOCK_FILE without saying HELLO (tests use this to misbehave).
 * 0, or -1 with a reason in err. */
int pumpd_connect_raw(struct pumpd_client *c, const char *dir, char *err, size_t n);

/* Connect, send HELLO(pid) and wait up to timeout_ms for WELCOME. 0 once accepted; -1 with a
 * reason in err (no pumpd, REJECT and why, no answer, ...), and the connection is closed. */
int pumpd_connect(struct pumpd_client *c, const char *dir, uint32_t pid, int timeout_ms, char *err, size_t n);

/* One message, without blocking. 0 sent; -1 not sent for any reason (including a full socket
 * buffer: pumpd is not reading). */
int pumpd_send(struct pumpd_client *c, enum pumpmsg_type type, uint32_t seq, uint32_t value);

/* Without blocking: 1 = one valid pumpd -> hub message in *m; 0 = nothing waiting;
 * -1 = closed, failed, or an invalid message (the connection can't be trusted any more). */
int pumpd_recv(struct pumpd_client *c, struct pumpmsg *m);

void pumpd_close(struct pumpd_client *c);

#endif
