/* Hub glue (owner: Sam; for Jim's review): connects the hub and its store to the watering engine
 * (src/analysis) and to pump control (src/actuator). Follows docs/engine-hub-integration.md.
 *
 * INTERIM DESIGN: pump control runs INSIDE the hub process with a SIMULATED relay
 * (actuator/pump_simfile.c), so that a full watering cycle can be tested on a PC through the real
 * hub and store. This is not the final design. Before a real pump is connected, pump control must
 * run as its own process under the supervisor: its hub-silence cutoff cannot protect against a
 * hung hub while it lives inside the hub (docs/engine-hub-integration.md §6a). */
#ifndef PLANT_WATER_H
#define PLANT_WATER_H

#include <stdbool.h>

#include "actuator/pump.h"
#include "actuator/pump_simfile.h"
#include "analysis/engine.h"
#include "store/store.h"

struct water {
    struct pump_simfile relay;
    struct pump pc;
    bool pump_ready;
    struct eng e;
    struct store *s;
    bool engine_ready;
    unsigned long events_logged, replayed;
};

/* FIRST at startup, before the store is opened: switch the (simulated) relay OFF. A crashed hub
 * may have left it on. Returns 0, or EXIT_SYSERR if OFF could not be confirmed (do not run). */
int water_pump_off(struct water *w, const char *dir);

/* After store_open: start the engine, replay the whole log into it, finish the restore and act
 * on its result (it may lock out). test_timings: short timings for tests only. Returns 0,
 * EXIT_USAGE or EXIT_SYSERR. */
int water_open(struct water *w, struct store *s, const char *dir, bool test_timings);

/* After a sample has been appended to the store: the same record. */
int water_on_sample(struct water *w, const struct record *r);

/* Once per pass of the hub's loop (at least once a second). */
int water_tick(struct water *w);

/* Milliseconds until the engine's next deadline (eng_next_deadline_ns), rounded up so the loop
 * wakes at or just after it; 0 if it has already passed; -1 if nothing is pending. The hub polls
 * no longer than this, so a stale sensor is noticed on time instead of up to 1 s late. */
int water_wake_ms(const struct water *w);

/* On the way out, before store_close: pump OFF, and the engine told about it. */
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
