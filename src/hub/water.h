/* Hub glue (owner: Sam; for Jim's review): connects the hub and its store to the watering engine
 * (src/analysis), and the engine to pumpd, the separate process that alone switches the relay
 * (hub/pumplink.h, src/pumpd). Follows docs/engine-hub-integration.md.
 *
 * The hub never opens the relay. Engine START/STOP requests go to pumpd; pumpd's STARTED/STOPPED
 * come back as eng_on_watering_started/_stopped. While pumpd is not connected the engine is
 * blocked (ENG_BLK_PUMP_UNAVAILABLE); if the link drops while a run is open, the engine is told
 * ENG_STOP_ACT_FAIL (an ACTUATOR lockout: nobody can say what the pump did). When pumpd reports
 * a run ended, its measured runtime is logged durably (REC_EV_WATER_END) before the engine hears
 * of it. */
#ifndef PLANT_WATER_H
#define PLANT_WATER_H

#include <stdbool.h>

#include "analysis/engine.h"
#include "hub/pumplink.h"
#include "store/store.h"

struct water {
    struct pumplink link;
    struct eng e;
    struct store *s;
    bool engine_ready;
    unsigned long events_logged, replayed, water_ends;
};

/* First, before the store is opened: set up the (not yet connected) link to pumpd in dir. */
void water_init(struct water *w, const char *dir);

/* After store_open: start the engine, replay the whole log into it, finish the restore and act
 * on its result (it may lock out). test_timings: short timings for tests only. Returns 0,
 * EXIT_USAGE or EXIT_SYSERR. */
int water_open(struct water *w, struct store *s, const char *dir, bool test_timings);

/* After a sample has been appended to the store: the same record. */
int water_on_sample(struct water *w, const struct record *r);

/* Once per pass of the hub's loop (at least once a second): talks to pumpd (reconnect, ALIVE,
 * its reports), then ticks the engine. */
int water_tick(struct water *w);

/* pumpd's socket, for the hub to poll; -1 while not connected. */
int water_pump_fd(const struct water *w);

/* Milliseconds until the engine's next deadline (eng_next_deadline_ns) or the pumpd link's (ALIVE,
 * reconnect), rounded up so the loop wakes at or just after it; 0 if it has already passed; -1 if
 * nothing is pending. The hub polls no longer than this, so a stale sensor is noticed on time
 * instead of up to 1 s late, and pumpd hears from the hub every PUMPLINK_ALIVE_MS. */
int water_wake_ms(const struct water *w);

/* On the way out, before store_close: close the link to pumpd (pumpd stops the pump when it drops)
 * and, if a run was open, tell the engine (ENG_STOP_ACT_FAIL, as for any lost run). */
int water_close(struct water *w);

/* A person acknowledged the lockout `reason` (docs/engine-hub-integration.md §5). If the engine is
 * not locked out, or is locked out for a different reason, nothing happens (logged; returns 0).
 * Otherwise, each step only after the previous record was appended with STORE_DURABLE (write and
 * fdatasync both succeeded): eng_acknowledge (ACK), eng_ack_saved (ACK_SAVED, the proof that the
 * ACK was confirmed durable), eng_ack_committed (clears the fault). If a save fails, returns that
 * error with the engine still locked out (the hub exits, as for any other failed save). Replay
 * clears the lockout only for the ACK + ACK_SAVED pair, so an ACK whose fdatasync failed never
 * clears it after a restart, even if its bytes are read back (engine.h, eng_ack_saved).
 * Returns 0 or EXIT_SYSERR. */
int water_ack(struct water *w, enum eng_lock reason);

#endif
