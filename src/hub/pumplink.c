/* The hub's side of its session with pumpd (owner: Sam). See pumplink.h. */
#include "hub/pumplink.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#define MS 1000000ull

static uint32_t ms_since(uint64_t now, uint64_t then)
{
    uint64_t d = now > then ? (now - then) / MS : 0;
    return d > UINT32_MAX ? UINT32_MAX : (uint32_t)d;
}

void pumplink_init(struct pumplink *pl, const char *dir, uint32_t pid)
{
    memset(pl, 0, sizeof *pl);
    snprintf(pl->dir, sizeof pl->dir, "%s", dir);
    pl->pid = pid;
    pl->c.fd = -1;
}

int pumplink_fd(const struct pumplink *pl) { return pl->c.fd; }
bool pumplink_up(const struct pumplink *pl) { return pl->c.fd >= 0 && pl->welcomed; }

/* Close the connection. If it was up, queue a PL_DOWN report (with the open run, if any). */
static void drop(struct pumplink *pl, uint64_t now, const char *why)
{
    if (pl->c.fd < 0)
        return;
    bool was_up = pl->welcomed;
    pumpd_close(&pl->c);
    pl->welcomed = false;
    pl->next_try_ns = now + PUMPLINK_RETRY_MS * MS;
    if (!was_up) {
        if (!pl->quiet)
            fprintf(stderr, "hub: pumpd not available (%s); retrying every %d ms\n", why, PUMPLINK_RETRY_MS);
        pl->quiet = true;
        return;
    }
    pl->drops++;
    struct pl_report r = {.kind = PL_DOWN, .run_open = pl->run_open};
    if (pl->run_open && pl->run_started)
        r.ran_ms = ms_since(now, pl->run_started_ns);
    fprintf(stderr, "hub: pumpd link DOWN (%s)%s; drops=%lu\n", why,
            pl->run_open ? ", with a run open: what the pump did is unknown" : "", pl->drops);
    pl->run_open = pl->run_started = false;
    pl->quiet = false;
    pl->down_pending = true;
    pl->down_rep = r;
}

static int send_msg(struct pumplink *pl, uint64_t now, enum pumpmsg_type type, uint32_t seq, uint32_t value)
{
    if (pumpd_send(&pl->c, type, seq, value) == 0) {
        pl->last_sent_ns = now;
        return 0;
    }
    pl->sends_failed++;
    char why[64];
    snprintf(why, sizeof why, "send %s failed: %s", pumpmsg_type_name(type), strerror(errno));
    drop(pl, now, why);
    return -1;
}

static void try_connect(struct pumplink *pl, uint64_t now)
{
    char err[160];
    pl->next_try_ns = now + PUMPLINK_RETRY_MS * MS;
    if (pumpd_connect_raw(&pl->c, pl->dir, err, sizeof err) < 0) {
        if (!pl->quiet)
            fprintf(stderr, "hub: pumpd not available (%s); retrying every %d ms\n", err, PUMPLINK_RETRY_MS);
        pl->quiet = true;
        return;
    }
    pl->hello_ns = now;
    if (pumpd_send(&pl->c, PM_HELLO, 0, pl->pid) < 0) {
        snprintf(err, sizeof err, "HELLO not sent: %s", strerror(errno));
        drop(pl, now, err);
        return;
    }
    pl->last_sent_ns = now;
}

int pumplink_due_ms(const struct pumplink *pl, uint64_t now)
{
    uint64_t due;
    if (pl->c.fd < 0)
        due = pl->next_try_ns;
    else if (!pl->welcomed)
        due = pl->hello_ns + (uint64_t)PUMPD_HELLO_MS * MS;
    else
        due = pl->last_sent_ns + (uint64_t)PUMPLINK_ALIVE_MS * MS;
    if (pl->down_pending || due <= now)
        return 0;
    uint64_t ms = (due - now + MS - 1) / MS;
    return ms > PUMPLINK_RETRY_MS ? PUMPLINK_RETRY_MS : (int)ms;
}

/* One message from pumpd while up. Returns 1 with a report, 0 if it was consumed silently. */
static int on_message(struct pumplink *pl, uint64_t now, const struct pumpmsg *m, struct pl_report *rep)
{
    switch (m->type) {
    case PM_STARTED:
        if (pl->run_open && !pl->run_started && m->seq == pl->run_seq) {
            pl->run_started = true;
            pl->run_started_ns = now;
            *rep = (struct pl_report){.kind = PL_STARTED, .state = m->state};
            return 1;
        }
        break;
    case PM_STOPPED:
        if (pl->run_open && m->seq == pl->run_seq) {
            pl->run_open = pl->run_started = false;
            *rep = (struct pl_report){.kind = PL_STOPPED, .ran_ms = m->value, .why = m->why, .state = m->state};
            return 1;
        }
        if (!pl->run_open && m->value > 0) {
            /* The pump ran and we had asked for nothing: the engine must hear about it. */
            fprintf(stderr, "hub: pumpd reports a run (seq %u, %u ms) the hub did not ask for\n", m->seq, m->value);
            *rep = (struct pl_report){.kind = PL_STOPPED, .ran_ms = m->value, .why = m->why, .state = m->state,
                                      .unexpected = true};
            return 1;
        }
        break;
    default: /* WELCOME or REJECT again: pumpd is confused, or this is not pumpd */
        drop(pl, now, "protocol error: unexpected message while connected");
        return 0;
    }
    pl->ignored++;
    fprintf(stderr, "hub: ignored %s seq %u from pumpd (open run %s seq %u); ignored=%lu\n",
            pumpmsg_type_name(m->type), m->seq, pl->run_open ? "yes" : "no", pl->run_seq, pl->ignored);
    return 0;
}

int pumplink_next(struct pumplink *pl, uint64_t now, struct pl_report *rep)
{
    *rep = (struct pl_report){0};
    for (;;) {
        if (pl->down_pending) {
            pl->down_pending = false;
            *rep = pl->down_rep;
            return 1;
        }
        if (pl->c.fd < 0) {
            if (now < pl->next_try_ns)
                return 0;
            try_connect(pl, now);
            if (pl->c.fd < 0)
                return 0;
        }
        struct pumpmsg m;
        int r = pumpd_recv(&pl->c, &m);
        if (r < 0) {
            drop(pl, now, "connection closed, failed, or an invalid message");
            continue;
        }
        if (!pl->welcomed) {
            if (r == 1 && m.type == PM_WELCOME) {
                pl->welcomed = true;
                pl->quiet = false;
                pl->connects++;
                fprintf(stderr, "hub: pumpd link UP (pump %s); connects=%lu\n", pumpmsg_state_name(m.state),
                        pl->connects);
                *rep = (struct pl_report){.kind = PL_UP, .state = m.state};
                return 1;
            }
            if (r == 1) {
                char why[64];
                snprintf(why, sizeof why, m.type == PM_REJECT ? "REJECT %s" : "%s instead of WELCOME",
                         m.type == PM_REJECT ? pumpmsg_reject_name(m.value) : pumpmsg_type_name(m.type));
                drop(pl, now, why);
                continue;
            }
            if (now - pl->hello_ns >= (uint64_t)PUMPD_HELLO_MS * MS)
                drop(pl, now, "no WELCOME in time");
            return 0;
        }
        if (r == 1) {
            if (on_message(pl, now, &m, rep))
                return 1;
            continue;
        }
        /* Nothing waiting: keep pumpd's hub timer fed. */
        if (now - pl->last_sent_ns >= (uint64_t)PUMPLINK_ALIVE_MS * MS && send_msg(pl, now, PM_ALIVE, 0, 0) < 0)
            continue; /* dropped: report it */
        return 0;
    }
}

int pumplink_start(struct pumplink *pl, uint64_t now, uint32_t dose_ms)
{
    if (!pumplink_up(pl) || pl->run_open)
        return -1;
    pl->run_seq = ++pl->seq;
    pl->run_open = true;
    pl->run_started = false;
    /* If the send fails the link drops, and the queued PL_DOWN carries this run (run_open). */
    (void)send_msg(pl, now, PM_START, pl->run_seq, dose_ms);
    return 0;
}

void pumplink_stop(struct pumplink *pl, uint64_t now)
{
    if (pumplink_up(pl))
        (void)send_msg(pl, now, PM_STOP, pl->run_seq, 0);
}

bool pumplink_close(struct pumplink *pl, uint64_t now, uint32_t *ran_ms)
{
    bool open = pl->run_open;
    *ran_ms = open && pl->run_started ? ms_since(now, pl->run_started_ns) : 0;
    if (pumplink_up(pl) && open)
        (void)pumpd_send(&pl->c, PM_STOP, pl->run_seq, 0); /* best effort; closing stops it anyway */
    pumpd_close(&pl->c);
    pl->welcomed = false;
    pl->run_open = pl->run_started = false;
    pl->down_pending = false;
    return open;
}
