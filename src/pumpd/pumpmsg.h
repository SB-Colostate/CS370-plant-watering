/* hub <-> pumpd messages (owner: Sam). AF_UNIX SOCK_SEQPACKET at <data dir>/PUMPD_SOCK_FILE.
 * Same host and compiler on both ends, so the struct is sent raw, one message per packet; the
 * receiver still checks the length, magic, version, type, direction and padding of every one.
 *
 * Session (see pumpd.c):
 *   hub -> pumpd  HELLO (value = hub pid), first message, within PUMPD_HELLO_MS of connecting
 *   pumpd -> hub  WELCOME (state) or REJECT (value = enum pumpmsg_reject), then pumpd closes
 *   hub -> pumpd  START (seq, value = dose ms) | STOP (seq) | ALIVE, at least once a second
 *   pumpd -> hub  STARTED (seq of the START) | STOPPED (seq, value = ran ms, why, state)
 * Delivery is not assumed: pumpd's own rules keep the pump safe whatever reaches the hub, and a
 * hub that misses STARTED/STOPPED finds out through its own timeouts. */
#ifndef PLANT_PUMPMSG_H
#define PLANT_PUMPMSG_H

#include <stddef.h>
#include <stdint.h>

#define PUMPD_SOCK_FILE "pumpd.sock" /* in the data dir; mode 0600 */
#define PUMPD_LOCK_FILE "pumpd.lock" /* flock: one pumpd per data dir */
#define PUMPD_HELLO_MS 1000          /* a new connection must say HELLO within this */
#define PUMPD_TICK_MS 100            /* pumpd checks the pump's limits at least this often */

#define PUMPMSG_MAGIC 0x4450u /* "PD" */
#define PUMPMSG_VERSION 1

enum pumpmsg_type {
    /* hub -> pumpd */
    PM_HELLO = 1,
    PM_START = 2,
    PM_STOP = 3,
    PM_ALIVE = 4,
    /* pumpd -> hub */
    PM_WELCOME = 16,
    PM_STARTED = 17,
    PM_STOPPED = 18,
    PM_REJECT = 19,
};

enum pumpmsg_reject {
    PM_REJ_BUSY = 1,      /* another hub is connected */
    PM_REJ_NOT_OWNER = 2, /* peer is not the same user as pumpd */
    PM_REJ_NO_HELLO = 3,  /* first message was not a valid HELLO, or none in time */
};

struct pumpmsg {
    uint16_t magic;
    uint8_t version;
    uint8_t type;   /* enum pumpmsg_type */
    uint32_t seq;   /* START/STOP: the hub's counter; STARTED/STOPPED: the START it belongs to */
    uint32_t value; /* HELLO: hub pid; START: dose ms; STOPPED: ran ms; REJECT: reason */
    uint8_t why;    /* STOPPED: enum pump_end */
    uint8_t state;  /* WELCOME/STARTED/STOPPED: enum pump_state after the event */
    uint16_t pad;   /* must be 0 */
};
_Static_assert(sizeof(struct pumpmsg) == 16, "pumpmsg layout changed");

/* A message of this type with these fields, magic/version/padding filled in. */
struct pumpmsg pumpmsg_make(enum pumpmsg_type type, uint32_t seq, uint32_t value);

/* NULL if the `len` bytes received in m are one valid message travelling in this direction
 * (from_hub: hub -> pumpd); otherwise what is wrong with it. */
const char *pumpmsg_check(const struct pumpmsg *m, size_t len, int from_hub);

const char *pumpmsg_type_name(unsigned type);
const char *pumpmsg_reject_name(unsigned reason);
const char *pumpmsg_state_name(unsigned state); /* enum pump_state: OFF, ON, FAULT */

#endif
