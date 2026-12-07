/* The hub's side of its session with pumpd (owner: Sam). pumpd is the ONLY process that switches
 * the relay; the hub asks it to (START/STOP) and keeps it informed that the hub is alive (ALIVE).
 * Protocol: src/pumpd/pumpmsg.h. Built on src/pumpd/client.c.
 *
 * Never blocks. The hub calls pumplink_next() on every pass of its loop (and polls pumplink_fd()
 * with a timeout of at most pumplink_due_ms()):
 *  - while down, it reconnects every PUMPLINK_RETRY_MS: connect, HELLO, wait for WELCOME (at most
 *    PUMPD_HELLO_MS);
 *  - while up, it sends ALIVE every PUMPLINK_ALIVE_MS (pumpd stops the pump after
 *    CFG_PUMP_HUB_TIMEOUT_MS without a message), and turns pumpd's STARTED/STOPPED into reports;
 *  - any failure (send, receive, an invalid or out-of-place message, pumpd closing) drops the link:
 *    it is down until a new WELCOME. pumpd stops the pump itself when the link drops.
 *
 * A run is "open" from START until the matching STOPPED or a drop. STARTED and STOPPED are matched
 * to the open run by seq; anything else is counted and logged, and never reaches the engine except
 * a STOPPED that says the pump ran with no run open (PL_STOPPED with .unexpected). */
#ifndef PLANT_PUMPLINK_H
#define PLANT_PUMPLINK_H

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

#include "pumpd/client.h"

#define PUMPLINK_ALIVE_MS 500  /* decision B4: well inside pumpd's 5 s hub timeout */
#define PUMPLINK_RETRY_MS 1000 /* reconnect attempts while pumpd is not there */

enum pl_kind {
    PL_NONE = 0,
    PL_UP,      /* WELCOME: pumpd accepted us; .state = pump state it reported */
    PL_DOWN,    /* the link dropped; .run_open: a run was open (we can't know what the pump did),
                 * .ran_ms = time since its STARTED (0 if none): a LOWER bound, not a measurement */
    PL_STARTED, /* the open run's START was carried out */
    PL_STOPPED, /* the open run ended: .ran_ms and .why (enum pump_end) as pumpd measured them;
                 * .unexpected: no run was open, yet pumpd says the pump ran */
};

struct pl_report {
    enum pl_kind kind;
    uint32_t ran_ms;
    uint8_t why;
    uint8_t state;
    bool run_open;
    bool unexpected;
};

struct pumplink {
    char dir[PATH_MAX];
    uint32_t pid;
    struct pumpd_client c;  /* c.fd < 0: not connected */
    bool welcomed;          /* up: pumpd said WELCOME */
    uint64_t hello_ns;      /* HELLO sent */
    uint64_t next_try_ns;   /* next connect attempt while down */
    uint64_t last_sent_ns;  /* last message to pumpd (any message resets its hub timer) */
    uint32_t seq;           /* last seq used for START */
    bool run_open, run_started;
    uint32_t run_seq;
    uint64_t run_started_ns;
    bool quiet;             /* a failed attempt was already logged: log the next only on success */
    bool down_pending;      /* a drop inside pumplink_start/_stop, for the next pumplink_next() */
    struct pl_report down_rep;
    unsigned long connects, drops, ignored, sends_failed;
};

/* dir: the data dir (pumpd.sock is there). pid: sent in HELLO. Not connected yet: the first
 * pumplink_next() tries. */
void pumplink_init(struct pumplink *pl, const char *dir, uint32_t pid);

/* The socket to poll for input, or -1. */
int pumplink_fd(const struct pumplink *pl);
bool pumplink_up(const struct pumplink *pl);

/* Ms until pumplink_next() has something to do on its own (ALIVE, reconnect, HELLO timeout):
 * 0 if now; never more than PUMPLINK_RETRY_MS. */
int pumplink_due_ms(const struct pumplink *pl, uint64_t now_ns);

/* Does what is due at now_ns and reads pumpd's messages. Returns 1 with one report in *rep, or 0
 * when there is nothing (more) to report. Call until it returns 0. */
int pumplink_next(struct pumplink *pl, uint64_t now_ns, struct pl_report *rep);

/* Ask for one dose. Only while up and with no run open: returns 0 (run open: STARTED/STOPPED, or a
 * PL_DOWN with .run_open if the send failed or the link drops, will follow), or -1 if nothing was
 * sent (down, or a run is already open). */
int pumplink_start(struct pumplink *pl, uint64_t now_ns, uint32_t dose_ms);

/* Ask for the pump OFF. Sent whenever up (pumpd ignores it with the pump already off). A failed
 * send drops the link. */
void pumplink_stop(struct pumplink *pl, uint64_t now_ns);

/* Close the link (pumpd stops the pump when it drops). Returns whether a run was open, with the
 * lower bound of its runtime in *ran_ms. */
bool pumplink_close(struct pumplink *pl, uint64_t now_ns, uint32_t *ran_ms);

#endif
