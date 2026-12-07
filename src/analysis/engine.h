/* Watering decision engine (owner: Sam).
 *
 * The engine decides WHEN the plant needs water and WHETHER it is safe to water. It never
 * touches hardware. It returns requests (ENG_REQ_START / ENG_REQ_STOP); a separate
 * pump-control layer decides whether to carry them out, enforces the 10-minute cap on its own,
 * and reports back what actually happened (eng_on_watering_started / _stopped).
 * A request is not a fact: after START the engine waits in ENG_START_REQUESTED, and only a
 * confirmation from pump control moves it to ENG_WATERING.
 *
 * Every input function ends by checking its own output (eng_enforce_output). An unsafe request
 * (dose out of range, start while blocked, start with no durable intent, a lost critical event)
 * is replaced by STOP and the engine locks out with ENG_LOCK_INTERNAL.
 *
 * What the engine does NOT do: switch anything off. ENG_REQ_STOP is a request, like START. If the
 * hub hangs, the engine stops being called at all. So pump control must enforce its own hard cap
 * (CFG_PUMP_CAP_MS) and turn the pump off on its own when it stops hearing from the hub, and the
 * supervisor must force the pump OFF when the hub dies or hangs. Those are separate from this
 * file and must not depend on it.
 *
 * Pure code: no system calls, no clock reads, no I/O, no malloc, no globals. Time is always an
 * argument, in CLOCK_MONOTONIC nanoseconds (the clock the sampler stamps every sample with), so
 * every behavior can be tested without hardware and without sleeping.
 *
 * Code: engine.c (parameters, output checks, sensor blocks, the decision and its phases, inputs),
 * history.c (rate limit, daily cap, restore from the log), verify.c (did the water arrive),
 * filters.c (median and smoothing). How the hub uses it: docs/engine-hub-integration.md.
 */
#ifndef PLANT_ENGINE_H
#define PLANT_ENGINE_H

#include <stdbool.h>
#include <stdint.h>

#include "analysis/filters.h"
#include "store/record.h" /* struct record, SENSOR_*, REC_F_* (header only, nothing to link) */

/* ---------------------------------------------------------------- parameters */

struct eng_params {
    /* Soil probe, raw ADC counts 0..1023. Our module reads ~0 when dry and RISES when wet.
     * A raw 0 is never trusted: in M3 the probe read exactly 0 in air, so a probe out of the
     * soil can't be told from very dry soil (see SOIL_RAIL). */
    int32_t soil_dry_enter; /* smoothed soil <= this: the soil counts as dry (> 0) */
    int32_t soil_dry_exit;  /* smoothed soil >= this: no longer dry (> dry_enter, for hysteresis) */
    int32_t soil_rail_high; /* reading pinned at or above this: probe fault */
    uint32_t dry_dwell_ms;  /* soil must stay dry this long before watering is requested */

    /* Reservoir. The HC-SR04 measures DISTANCE from the sensor down to the water surface, in mm.
     * A LARGER distance means LESS water. Convert with eng_water_height_mm(); never compare
     * raw distances when you mean "more" or "less" water. */
    int32_t level_empty_dist_mm; /* distance when the water is down at the pump inlet */
    int32_t level_full_dist_mm;  /* distance when the tank is full; must be < empty_dist */
    int32_t level_reserve_mm;    /* water height above "empty" required to start watering */
    int32_t level_hyst_mm;       /* once low, water must reach reserve + this to count as OK */
    uint32_t level_confirm;      /* consecutive filtered readings needed to change OK <-> LOW */
    uint32_t no_echo_run;        /* this many no-echo readings in a row: LEVEL_NO_ECHO */
    uint32_t soil_rail_run;      /* this many readings at the top rail in a row: SOIL_RAIL (a 0
                                  * sets it at once); this many good ones in a row to clear */

    /* Watering limits. pump_cap_ms is enforced by the pump-control layer and the supervisor;
     * the engine only guarantees it never asks for a dose that long. */
    uint32_t dose_ms;
    uint32_t pump_cap_ms;     /* <= CFG_PUMP_CAP_MS (10 min); tests may lower it */
    uint32_t min_interval_ms; /* between the starts of two waterings (>= 24 h / ENG_HISTORY) */
    uint32_t daily_dose_ms;   /* total requested dose allowed in any 24 h window */
    uint32_t start_confirm_ms; /* pump control must confirm a START within this */
    uint32_t stop_grace_ms;    /* ...and a stop (dose end or STOP) within this; dose + 2 * grace
                                * must stay below pump_cap_ms */

    /* Verification: did the water arrive? Compared before (at the request) vs. after (end of
     * the window), on FILTERED values. A change within +-noise is "no change"; at least *_min is
     * "changed"; anything else (between them, or the wrong way) is too unclear to call. */
    uint32_t verify_window_ms; /* after the pump stops, wait this long for the soil to respond */
    int32_t level_noise_mm;    /* water height changes this small are noise */
    int32_t level_drop_min_mm; /* water height must fall at least this much to count as a drop */
    int32_t soil_noise;        /* soil changes this small are noise (raw counts) */
    int32_t soil_rise_min;     /* soil must rise at least this much to count as wetter */
    uint32_t max_inconclusive; /* this many INCONCLUSIVE results in a row (no OK between): lockout */

    /* Sensor health. */
    uint32_t stale_ms;  /* no REAL reading for this long: stale. Also the filters' max gap */
    uint32_t warmup_ms; /* fresh data needed after start before the engine trusts it */
};

/* Fills p from config.h (CFG_PUMP_CAP_MS, CFG_ENG_*). */
void eng_params_default(struct eng_params *p);
/* NULL if p is usable; otherwise a short description of the first problem found. */
const char *eng_params_check(const struct eng_params *p);

/* Water height in mm above "empty" for a measured distance. Negative means below the inlet.
 * Example: empty_dist 200, full_dist 40. Distance 190 -> 10 mm of water; distance 60 -> 140 mm. */
int32_t eng_water_height_mm(const struct eng_params *p, int32_t dist_mm);

/* ---------------------------------------------------------------- states and codes */

/* Where the engine is in the watering cycle. Numbers are stable: they will be written to disk. */
enum eng_phase {
    ENG_IDLE = 0,            /* soil not dry, or waiting */
    ENG_DRY_DWELL = 1,       /* soil dry; waiting dry_dwell_ms before asking to water */
    ENG_START_REQUESTED = 2, /* START sent; pump control has NOT confirmed the pump is running */
    ENG_WATERING = 3,        /* pump control confirmed the pump started */
    ENG_VERIFYING = 4,       /* dose over; watching both sensors to check the water arrived */
    ENG_LOCKOUT = 5,         /* a fault that needs a person; no watering until acknowledged */
};

/* Why watering is not allowed right now. Any bit set blocks a start; the ENG_BLK_SAFETY ones also
 * stop a dose in progress. These clear by themselves when the condition goes away. */
enum {
    ENG_BLK_SOIL_STALE = 1u << 0,    /* no recent soil sample */
    ENG_BLK_LEVEL_STALE = 1u << 1,   /* no recent level sample */
    ENG_BLK_LEVEL_NO_ECHO = 1u << 2, /* the ultrasonic keeps getting no echo */
    ENG_BLK_SOIL_RAIL = 1u << 3,     /* soil reads 0 (untrusted) or is pinned at the top rail */
    ENG_BLK_RESERVOIR_LOW = 1u << 4, /* reservoir not confirmed OK: low, or not known yet */
    ENG_BLK_WARMUP = 1u << 5,        /* not enough fresh data since start */
    ENG_BLK_RATE_LIMIT = 1u << 6,    /* last watering started < min_interval_ms ago */
    ENG_BLK_DAILY_CAP = 1u << 7,     /* daily_dose_ms used up */
    ENG_BLK_PUMP_UNAVAILABLE = 1u << 8, /* pump control (pumpd) not connected: eng_set_pump_available */
};
#define ENG_BLK_ALL 0x1FFu
/* Blocks that also STOP a watering in progress. RATE_LIMIT and DAILY_CAP are not among them:
 * they are set by the start itself. Nor is PUMP_UNAVAILABLE: if the link to pump control drops
 * during a watering, the hub reports that as ENG_STOP_ACT_FAIL (an ACTUATOR lockout), because
 * nobody can say what the pump did. */
#define ENG_BLK_SAFETY                                                                     \
    (ENG_BLK_SOIL_STALE | ENG_BLK_LEVEL_STALE | ENG_BLK_LEVEL_NO_ECHO | ENG_BLK_SOIL_RAIL | \
     ENG_BLK_RESERVOIR_LOW)

/* What the engine believes about the reservoir. Only ENG_RES_OK allows watering. */
enum eng_reservoir {
    ENG_RES_UNKNOWN = 0, /* not confirmed yet (start, or level data restarted after a gap) */
    ENG_RES_OK = 1,      /* level_confirm readings in a row at or above reserve + hyst */
    ENG_RES_LOW = 2,     /* level_confirm readings in a row below reserve */
};

/* Result of checking one watering with both sensors. */
enum eng_diag {
    ENG_DIAG_NONE = 0,
    ENG_DIAG_OK = 1,                 /* level dropped as expected and soil rose */
    ENG_DIAG_PUMP_NO_FLOW = 2,       /* level unchanged, soil unchanged */
    ENG_DIAG_LEAK_OR_PROBE_OUT = 3,  /* level dropped, soil unchanged: can't tell which */
    ENG_DIAG_LEVEL_NOT_TRACKING = 4, /* level unchanged, soil rose */
    ENG_DIAG_INCONCLUSIVE = 5,       /* changes too small to call, or a sensor went stale */
    ENG_DIAG_CHANNELING = 6,         /* reserved: not implemented until we record an episode */
    ENG_DIAG_CANCELLED = 7,          /* start cancelled before the pump ran: no water moved */
};

/* Why the engine is in ENG_LOCKOUT. The first reason is kept. */
enum eng_lock {
    ENG_LOCK_NONE = 0,
    ENG_LOCK_PUMP_NO_FLOW = 1,
    ENG_LOCK_LEAK_OR_PROBE_OUT = 2,
    ENG_LOCK_LEVEL_NOT_TRACKING = 3,
    ENG_LOCK_PUMP_TIMEOUT = 4,       /* the pump-control layer's hard cap fired */
    ENG_LOCK_UNFINISHED_WATERING = 5,/* log has a watering intent with no completion */
    ENG_LOCK_ACTUATOR = 6,           /* pump-control layer could not switch */
    ENG_LOCK_UNEXPECTED_PUMP = 7,    /* pump ran without the engine asking */
    ENG_LOCK_INTERNAL = 8,           /* the engine's own output check failed: an engine bug */
    ENG_LOCK_TOO_MANY_INCONCLUSIVE = 9, /* waterings keep happening but can't be confirmed */
};

/* ---------------------------------------------------------------- inputs from pump control */

/* Why a dose ended, as reported by the pump-control layer. */
enum eng_stop {
    ENG_STOP_DOSE_DONE = 1, /* ran the requested dose */
    ENG_STOP_REQUESTED = 2, /* stopped because the engine sent ENG_REQ_STOP */
    ENG_STOP_CAP = 3,       /* its own hard cap fired */
    ENG_STOP_ACT_FAIL = 4,  /* could not switch the pump, or lost contact with it */
};

/* ---------------------------------------------------------------- outputs */

enum eng_request {
    ENG_REQ_NONE = 0,
    ENG_REQ_START = 1, /* please run one dose of dose_ms. A request only: pump control may
                        * refuse, and nothing is running until eng_on_watering_started. */
    ENG_REQ_STOP = 2,  /* please make sure the pump is off, now */
};

/* Things the hub should log, as records of the matching REC_EV_* kind (see
 * docs/engine-hub-integration.md; not added to record.h yet). */
enum eng_event_kind {
    ENG_EV_NONE = 0,         /* for eng_restore_event only: a log record that is not ours */
    ENG_EV_PHASE = 1,        /* value = new enum eng_phase */
    ENG_EV_BLOCKS = 2,       /* value = new block mask */
    ENG_EV_WATER_INTENT = 3, /* value = dose_ms; durable, must be on disk BEFORE the pump starts */
    ENG_EV_DIAG = 4,         /* value = enum eng_diag */
    ENG_EV_LOCKOUT = 5,      /* value = enum eng_lock; durable */
    ENG_EV_ACK = 6,          /* a person cleared the lockout; value = the reason it had; durable */
    ENG_EV_ACK_SAVED = 7,    /* the ACK just before it was saved durably; value = the same reason;
                              * durable. Emitted only after the hub confirmed the ACK's save. */
    ENG_EV_WATER_END = 8,    /* for eng_restore_event only (the engine never emits it): pump control
                              * reported how long the relay was really on. value = ENG_WATER_END_VALUE */
};
/* WATER_END value: the measured runtime in ms (capped at 2^24 - 1) in the low 24 bits, pump
 * control's reason (enum pump_end) in the top 8. It only ever makes the daily cap STRICTER (each
 * watering counts max(dose, ran)); it closes nothing: a WATER_INTENT is still closed only by a DIAG
 * or LOCKOUT, so a missing or corrupt WATER_END cannot clear a fault or free capacity. */
#define ENG_WATER_END_MS_MAX 0xFFFFFFu
#define ENG_WATER_END_VALUE(ran_ms, why) \
    ((int32_t)((((uint32_t)(why) & 0xFFu) << 24) | ((ran_ms) > ENG_WATER_END_MS_MAX ? ENG_WATER_END_MS_MAX : (uint32_t)(ran_ms))))
#define ENG_WATER_END_RAN_MS(value) ((uint32_t)(value) & ENG_WATER_END_MS_MAX)
#define ENG_WATER_END_WHY(value) ((uint32_t)(value) >> 24)
/* Every watering attempt (WATER_INTENT) is closed by exactly one durable DIAG or LOCKOUT event.
 * After a restart, an intent with neither is an unfinished watering. */

#define ENG_MAX_EVENTS 8
/* Slots only critical events may use. One call emits at most one of each critical kind
 * (eng_check_output enforces that), so critical events can never be crowded out. */
#define ENG_RESERVED_EVENTS 4

struct eng_event {
    enum eng_event_kind kind;
    int32_t value;
    bool durable; /* must reach disk (fdatasync) before the hub acts on the request */
};

/* Filled by every input function (it is cleared first). The hub appends the events in order,
 * then passes the request to pump control. If either dropped count is nonzero the hub must log
 * an ERROR line itself: those events never reached the log. */
struct eng_out {
    enum eng_request request;
    uint32_t dose_ms;          /* set only with ENG_REQ_START; always in (0, pump cap) */
    unsigned n_events;
    unsigned dropped_info;     /* PHASE/BLOCKS events that did not fit: missing from the log only */
    unsigned dropped_critical; /* INTENT/DIAG/LOCKOUT that did not fit: never expected; forces STOP */
    struct eng_event ev[ENG_MAX_EVENTS];
};

/* WATER_INTENT, DIAG, LOCKOUT, ACK and ACK_SAVED are critical: they may use the reserved slots. */
bool eng_event_is_critical(enum eng_event_kind k);
/* Appends one event. Non-critical events may use only ENG_MAX_EVENTS - ENG_RESERVED_EVENTS
 * slots. Returns false (and counts the drop) if the event did not fit. */
bool eng_out_push(struct eng_out *out, enum eng_event_kind kind, int32_t value, bool durable);

/* ---------------------------------------------------------------- the engine */

#define ENG_DAY_MS 86400000u
/* Watering starts remembered for the rate limit and the daily cap (last 24 h). With
 * min_interval_ms >= ENG_DAY_MS / ENG_HISTORY, live operation can never fill it. */
#define ENG_HISTORY 32

struct eng_start {
    int64_t t_ns;     /* when it was requested, on THIS boot's monotonic clock (restored
                       * starts from before this boot can be negative) */
    uint32_t dose_ms; /* dose counted against the daily cap */
};

/* A start read back from the log, timed on a "continuous" clock that joins boots end to end. */
struct eng_restored {
    uint64_t c_ns;
    uint32_t dose_ms;
};

/* All fields are private: read them through the accessors below. Public only so the hub can
 * keep the engine on its stack. */
struct eng {
    struct eng_params p;
    enum eng_phase phase;
    uint32_t blocks;
    enum eng_lock lock_reason;
    uint64_t now_ns; /* latest time seen from any input */

    bool params_ok;

    struct soil_filter soil;
    uint32_t soil_rail_run; /* raw readings in a row at a rail (0, or >= soil_rail_high) */
    uint32_t soil_ok_run;   /* raw readings in a row between the rails */
    bool soil_rail;

    struct level_filter level;
    enum eng_reservoir res;
    uint32_t res_low_run, res_ok_run; /* filtered readings in a row below / above the reserve */
    uint64_t level_resets_seen;      /* level.resets when we last looked */

    bool warm_started, warm_done;
    uint64_t warm_start_ns;

    bool soil_dry;         /* smoothed soil is dry (with hysteresis) and trustworthy */
    uint64_t dry_since_ns; /* when the current dry stretch began (valid in ENG_DRY_DWELL) */

    struct eng_start hist[ENG_HISTORY]; /* starts in the last 24 h, oldest first */
    unsigned n_hist;
    uint64_t capped_until_ns; /* history overflowed (corrupt log?): treat as capped until then */

    /* Restore (before live input): see eng_restore_event. */
    bool live;                /* live input has started: restore is closed */
    bool r_have;              /* r_last is set */
    uint64_t r_last;          /* monotonic time of the last record replayed */
    uint64_t r_offset;        /* added to monotonic times to get the continuous clock */
    struct eng_restored pending[ENG_HISTORY];
    unsigned n_pending;
    bool r_overflow;
    uint64_t restored;        /* WATER_INTENT events accepted */
    bool r_open;              /* the last WATER_INTENT replayed has no closing DIAG/LOCKOUT */
    bool r_locked;            /* a lockout replayed with no confirmed ACK after it */
    enum eng_lock r_lock_reason;
    bool r_ack;               /* the record replayed last was an ACK of r_lock_reason */
    uint64_t r_intent_c;      /* continuous time of the open intent (r_open) in pending[] */
    bool pump_unavailable;    /* eng_set_pump_available(false): blocks a start */

    uint32_t inconclusive_run; /* INCONCLUSIVE results since the last OK or ACK */
    bool ack_pending;          /* ACK emitted, not yet confirmed saved by the hub */
    bool ack_saved_pending;    /* ACK_SAVED emitted, not yet confirmed saved by the hub */

    /* The current watering. */
    uint64_t requested_ns;      /* START requested */
    uint64_t started_ns;        /* pump control confirmed the start */
    bool stop_requested;        /* we asked for STOP and it is not confirmed yet */
    uint64_t stop_requested_ns;
    uint32_t ran_ms;            /* as reported when the dose ended */
    enum eng_stop stop_why;

    /* Verification of the current watering. */
    int32_t soil_before;        /* smoothed soil at the request */
    int32_t water_before_mm;    /* filtered water height at the request */
    int32_t soil_peak;          /* highest smoothed soil since the request */
    uint64_t verify_start_ns;   /* pump stopped */
    bool verify_data_lost;      /* a sensor was stale/no-echo/at the rail since the request */
    int32_t verify_level_drop_mm, verify_soil_rise; /* what was measured (if anything) */
    enum eng_diag last_diag;

    uint64_t samples;            /* accepted samples */
    uint64_t rejected;           /* records that were not a valid soil/level sample */
    uint64_t unexpected_reports; /* pump-control reports that did not match our phase */
    uint64_t internal_faults;    /* outputs rejected by eng_enforce_output */
};

/* Returns 0. Returns -1 if the params are invalid: the engine is then left in ENG_LOCKOUT with
 * every block set, so it can never request watering. */
int eng_init(struct eng *e, const struct eng_params *p, uint64_t now_ns);

/* A soil or level record, exactly as the hub stored it. Event records and malformed samples
 * are counted in `rejected` and otherwise ignored. */
void eng_on_sample(struct eng *e, const struct record *r, struct eng_out *out);

/* After a restart, the hub replays the log so that a restart (or reboot) can neither reset the
 * limits nor clear a fault. Call after eng_init and before any live input:
 *   - eng_restore_event() for log records, oldest first. kind is the engine event the record
 *     holds, or ENG_EV_NONE for any other record (samples, START...): only its time is used.
 *     Pass every engine event in the log, unfiltered.
 *   - eng_restore_done() once at the end, and handle its output like any other (it may lock out
 *     and request STOP). The first live input calls it if the hub forgets.
 * What is rebuilt:
 *   - rate limit and daily cap, from WATER_INTENT, each counting max(dose, ran) when a WATER_END
 *     follows it before it is closed (ran = the runtime pump control measured);
 *   - a lockout, from LOCKOUT, or derived from a fault DIAG or from the INCONCLUSIVE run reaching
 *     max_inconclusive (in case the LOCKOUT record itself was lost). Only a CONFIRMED
 *     acknowledgement clears it: an ACK of the current lock reason IMMEDIATELY followed by an
 *     ACK_SAVED of the same reason (no other record of any kind between them). An ACK alone, an
 *     ACK_SAVED alone, a pair for another reason, or a pair split by another record clears nothing;
 *   - the INCONCLUSIVE run (DIAG OK and a confirmed acknowledgement reset it);
 *   - an intent with no closing DIAG/LOCKOUT: ENG_LOCK_UNFINISHED_WATERING.
 * Times: t_ns is the record's CLOCK_MONOTONIC time, which restarts at every boot. The engine
 * sees a reboot wherever the time goes backwards and joins the boots end to end, counting the
 * time between them as zero. That gives a LOWER BOUND on how long ago each start was, so a past
 * start can only look more recent than it really was. The more records replayed, the tighter.
 * Unreadable values are read the cautious way: a dose <= 0 or >= the pump cap counts as a full
 * cap; an unknown lock reason still locks (as INTERNAL); an unknown DIAG counts as INCONCLUSIVE. */
void eng_restore_event(struct eng *e, enum eng_event_kind kind, int32_t value, uint64_t t_ns);
void eng_restore_done(struct eng *e, struct eng_out *out);

/* Clearing a lockout takes three steps, so a fault is cleared only once a record proving that the
 * acknowledgement reached the disk is itself on its way there:
 *   1. eng_acknowledge(): a person has looked at the plant. Emits a durable ACK (value = the lock
 *      reason) and marks it pending. The engine STAYS in ENG_LOCKOUT (and keeps requesting STOP).
 *      Calling it again while pending emits the ACK again (for a hub that retries the save).
 *   2. eng_ack_saved(): the hub calls this only after the ACK was appended durably (write and
 *      fdatasync both succeeded). Emits a durable ACK_SAVED of the same reason. Still locked out.
 *   3. eng_ack_committed(): the hub calls this only after the ACK_SAVED was appended durably. Only
 *      now: back to IDLE, the INCONCLUSIVE run reset.
 * If a save fails the hub must not call the next step (and exits). Why two records: after a
 * failed fdatasync nobody can say whether the ACK's bytes reached the disk, and they may still
 * be read back after a restart. ACK_SAVED is written only after the ACK's fdatasync succeeded,
 * so an ACK_SAVED in the log proves its ACK was confirmed durable; replay (eng_restore_event)
 * clears a lockout only for that pair. An ACK_SAVED whose own fdatasync failed may still be read
 * back after a restart; that is accepted, because its ACK was already confirmed.
 * The rate limit and daily cap are NOT reset. All three are no-ops unless locked out and called
 * in order. (Getting the acknowledgement to the engine is the hub's job: plantctl -> hub.) */
void eng_acknowledge(struct eng *e, uint64_t now_ns, struct eng_out *out);
void eng_ack_saved(struct eng *e, uint64_t now_ns, struct eng_out *out);
void eng_ack_committed(struct eng *e, uint64_t now_ns, struct eng_out *out);

/* Whether pump control (pumpd) is connected and can take a START. Starts out available (true),
 * so an engine used on its own behaves as before; the hub sets it false before its first live
 * input and true once pumpd has accepted it. While false, ENG_BLK_PUMP_UNAVAILABLE blocks a new
 * watering (from the next input call on); it never stops one (see ENG_BLK_SAFETY). */
void eng_set_pump_available(struct eng *e, bool available);

/* Call at least once per second, and at eng_next_deadline_ns(). Drives the time-based rules. */
void eng_tick(struct eng *e, uint64_t now_ns, struct eng_out *out);

/* The earliest time after the engine's current time (the latest time any input gave it) at which
 * eng_tick() could change something by itself: a sensor going stale, the warm-up or the dry dwell
 * ending, the start-confirm / stop-grace / dose-overrun / cap timeouts, the verify window ending,
 * a start leaving the rate limit or the 24 h window. 0 if nothing is pending.
 * A nonzero result is always LATER than the engine's current time, so a caller that sleeps until
 * it and then calls eng_tick() with a time at or after it gets a later deadline next time: an
 * expired deadline can never wake the caller again (no busy loop). Deadlines that passed without
 * changing anything (a dwell that ended while blocked) are not returned.
 * Waking up only once a second, the hub noticed a stale sensor up to 1 s late (E14: 5.88 s). */
uint64_t eng_next_deadline_ns(const struct eng *e);

/* Reports from the pump-control layer: what actually happened, as opposed to what was requested.
 * "Started" is expected only in ENG_START_REQUESTED. A start the engine did not ask for, or a
 * stop saying the pump ran when the engine had not asked, is ENG_LOCK_UNEXPECTED_PUMP. */
void eng_on_watering_started(struct eng *e, uint64_t now_ns, struct eng_out *out);
void eng_on_watering_stopped(struct eng *e, uint64_t now_ns, uint32_t ran_ms, enum eng_stop why,
                             struct eng_out *out);

/* NULL if `out` is safe to hand to the hub; otherwise what is wrong with it. Rules:
 *  - no critical event was dropped, and at most one of each critical kind was emitted;
 *  - START only from ENG_START_REQUESTED, with no blocks set, with 0 < dose_ms < pump_cap_ms
 *    and dose_ms < CFG_PUMP_CAP_MS (checked again here even though the params were checked),
 *    and with a durable WATER_INTENT carrying the same dose_ms;
 *  - dose_ms is 0 unless the request is START. */
const char *eng_check_output(const struct eng *e, const struct eng_out *out);
/* Called last by every input function. If eng_check_output fails: the request becomes STOP,
 * the engine enters ENG_LOCKOUT with ENG_LOCK_INTERNAL, and internal_faults is counted.
 * Public so tests can hand it deliberately bad outputs. */
void eng_enforce_output(struct eng *e, struct eng_out *out);

enum eng_phase eng_phase(const struct eng *e);
uint32_t eng_blocks(const struct eng *e);
enum eng_lock eng_lock_reason(const struct eng *e);
enum eng_reservoir eng_reservoir(const struct eng *e);
/* The DECISION that the plant needs water: soil dry for dry_dwell_ms in ENG_DRY_DWELL. It does not
 * mean a start was requested: that also needs every block clear (sensors, reservoir, rate limit,
 * daily cap), and the request itself is only a request. */
bool eng_needs_water(const struct eng *e);
enum eng_diag eng_last_diag(const struct eng *e);

/* The fusion table, as a pure function of the two measured changes (water height drop in mm,
 * soil rise in counts). Returns OK, PUMP_NO_FLOW, LEAK_OR_PROBE_OUT, LEVEL_NOT_TRACKING, or
 * INCONCLUSIVE when either change is too unclear to call. The engine calls it only for a full
 * dose with clean data from both sensors; otherwise the result is INCONCLUSIVE without asking. */
enum eng_diag eng_classify(const struct eng_params *p, int32_t level_drop_mm, int32_t soil_rise);

/* Short stable names for logs and plantctl. Unknown values give "?". */
const char *eng_phase_name(enum eng_phase ph);
const char *eng_block_name(uint32_t one_bit);
const char *eng_diag_name(enum eng_diag d);
const char *eng_lock_name(enum eng_lock l);
const char *eng_request_name(enum eng_request r);
const char *eng_reservoir_name(enum eng_reservoir r);

#endif
