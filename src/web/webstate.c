/* plantweb's incremental, read-only view of the log (webstate.h). */
#include "web/webstate.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "common/config.h"

uint64_t web_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* Forget everything read so far (the fd stays as it is). */
static void reset(struct webstate *ws)
{
    ws->next = ws->total = 0;
    ws->stuck = false;
    ws->have_soil = ws->have_level = ws->have_phase = ws->have_blocks = ws->have_lock = false;
    ws->have_intent = ws->have_result = false;
    struct eng_params p;
    eng_params_default(&p);
    ws->eng_ok = eng_init(&ws->e, &p, web_mono_ns()) == 0;
}

void webstate_init(struct webstate *ws, const char *dir)
{
    memset(ws, 0, sizeof *ws);
    snprintf(ws->dir, sizeof ws->dir, "%s", dir);
    ws->fd = -1;
    reset(ws);
}

void webstate_close(struct webstate *ws)
{
    if (ws->fd >= 0)
        close(ws->fd);
    ws->fd = -1;
}

/* Log record -> engine event kind. Same mapping as the hub's replay (eng_kind in src/hub/water.c)
 * and plantctl's eng_kind_of. */
static enum eng_event_kind eng_kind_of(const struct record *r)
{
    if (!(r->flags & REC_F_EVENT) || r->sensor_id != SENSOR_SYSTEM)
        return ENG_EV_NONE;
    switch (REC_EVENT_KIND(r->flags)) {
    case REC_EV_WATER_INTENT: return ENG_EV_WATER_INTENT;
    case REC_EV_DIAG: return ENG_EV_DIAG;
    case REC_EV_LOCKOUT: return ENG_EV_LOCKOUT;
    case REC_EV_ACK: return ENG_EV_ACK;
    case REC_EV_PHASE: return ENG_EV_PHASE;
    case REC_EV_BLOCKS: return ENG_EV_BLOCKS;
    case REC_EV_ACK_SAVED: return ENG_EV_ACK_SAVED;
    case REC_EV_WATER_END: return ENG_EV_WATER_END;
    default: return ENG_EV_NONE;
    }
}

/* One record, in log order. The same bookkeeping as plantctl's engine_status. */
static void apply(struct webstate *ws, const struct record *r)
{
    enum eng_event_kind k = eng_kind_of(r);
    if (ws->eng_ok)
        eng_restore_event(&ws->e, k, k == ENG_EV_NONE ? 0 : r->value, r->mono_ns);
    if (!(r->flags & REC_F_EVENT)) {
        if (r->sensor_id == SENSOR_SOIL)
            ws->soil = *r, ws->have_soil = true;
        else if (r->sensor_id == SENSOR_LEVEL)
            ws->level = *r, ws->have_level = true;
    } else if (r->sensor_id == SENSOR_SYSTEM) {
        switch (REC_EVENT_KIND(r->flags)) {
        case REC_EV_START: ws->have_phase = ws->have_blocks = false; break;
        case REC_EV_PHASE: ws->phase = *r, ws->have_phase = true; break;
        case REC_EV_BLOCKS: ws->blocks = *r, ws->have_blocks = true; break;
        case REC_EV_WATER_INTENT: ws->intent = *r, ws->have_intent = true, ws->have_result = false; break;
        case REC_EV_DIAG:
            if (ws->have_intent && !ws->have_result)
                ws->result = *r, ws->have_result = true;
            break;
        case REC_EV_LOCKOUT:
            if (!ws->have_lock)
                ws->lock = *r, ws->have_lock = true; /* the engine keeps the first reason */
            if (ws->have_intent && !ws->have_result)
                ws->result = *r, ws->have_result = true;
            break;
        }
    }
    if (ws->eng_ok && !ws->e.r_locked)
        ws->have_lock = false; /* cleared by the replay itself (an ACK + ACK_SAVED pair) */
}

/* Makes sure fd is the file now at DIR/plant.plog; starts over if it is a different one. */
static void open_log(struct webstate *ws)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", ws->dir, CFG_LOG_FILE) >= (int)sizeof path)
        return;
    struct stat now;
    if (stat(path, &now) < 0) {
        if (ws->fd >= 0) { /* the log went away: show it as missing */
            webstate_close(ws);
            reset(ws);
        }
        return;
    }
    if (ws->fd >= 0 && now.st_dev == ws->dev && now.st_ino == ws->ino)
        return;
    webstate_close(ws);
    reset(ws);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0)
        return;
    if (fstat(fd, &st) < 0) {
        close(fd);
        return;
    }
    ws->fd = fd;
    ws->dev = st.st_dev;
    ws->ino = st.st_ino;
}

void webstate_read(struct webstate *ws, uint32_t max)
{
    open_log(ws);
    if (ws->fd < 0)
        return;
    struct stat st;
    if (fstat(ws->fd, &st) < 0)
        return;
    uint64_t whole = (uint64_t)st.st_size / REC_SIZE;
    ws->total = whole > UINT32_MAX ? UINT32_MAX : (uint32_t)whole;
    if (ws->total < ws->next) { /* got shorter: not an append-only log we know, start over */
        reset(ws);
        ws->total = whole > UINT32_MAX ? UINT32_MAX : (uint32_t)whole;
    }
    ws->stuck = false;
    enum { CHUNK = 128 };
    uint8_t buf[CHUNK * REC_SIZE];
    uint32_t done = 0;
    while (ws->next < ws->total && done < max) {
        uint32_t n = ws->total - ws->next;
        if (n > CHUNK)
            n = CHUNK;
        if (n > max - done)
            n = max - done;
        ssize_t got = pread(ws->fd, buf, (size_t)n * REC_SIZE, (off_t)ws->next * REC_SIZE);
        if (got < REC_SIZE)
            return; /* error or nothing: try again on the next pass */
        n = (uint32_t)((size_t)got / REC_SIZE);
        for (uint32_t i = 0; i < n; i++) {
            struct record r;
            if (record_decode(buf + (size_t)i * REC_SIZE, &r) != REC_OK || r.seq != ws->next) {
                ws->stuck = true; /* not valid (yet): retried on the next pass */
                return;
            }
            apply(ws, &r);
            ws->next++;
            done++;
        }
    }
}

bool webstate_caught_up(const struct webstate *ws)
{
    return ws->next >= ws->total || ws->stuck;
}

void webstate_engine(const struct webstate *ws, int hub, struct web_engine *out)
{
    memset(out, 0, sizeof *out);
    if (!ws->eng_ok) {
        out->unknown = true;
        return;
    }
    /* Finish the replay on a copy, so later records can still be added to ws->e. */
    struct eng e = ws->e;
    struct eng_out eo;
    eng_restore_done(&e, &eo);
    for (unsigned i = 0; i < eo.n_events; i++)
        if (eo.ev[i].kind == ENG_EV_LOCKOUT)
            out->derived = true;
    out->why = eng_lock_reason(&e);
    /* With a hub running, an intent without a result is the watering going on right now. */
    out->in_progress = out->derived && out->why == ENG_LOCK_UNFINISHED_WATERING && hub == 1;
    out->locked = eng_phase(&e) == ENG_LOCKOUT && !out->in_progress;
    if (!out->locked)
        out->why = ENG_LOCK_NONE;
}

/* ---------------------------------------------------------------- processes, from plant.log */

/* The value of " key=" in line (cut at the first space) into out. false if it isn't there. */
static bool field(const char *line, const char *key, char *out, size_t n)
{
    char pat[32];
    snprintf(pat, sizeof pat, " %s=", key);
    const char *p = strstr(line, pat);
    if (!p)
        return false;
    p += strlen(pat);
    size_t len = strcspn(p, " ");
    if (len >= n)
        len = n - 1;
    memcpy(out, p, len);
    out[len] = '\0';
    return true;
}

static long long field_ll(const char *line, const char *key, long long dflt)
{
    char v[32];
    return field(line, key, v, sizeof v) ? strtoll(v, NULL, 10) : dflt;
}

/* One soak log line, in order. Only the supervisor's own fields: the child's heartbeat after
 * " hb=" is cut off first, since it has keys of its own (pid=...). */
static void proc_line(char *line, struct web_proc procs[WEB_NPROCS])
{
    char *hb = strstr(line, " hb=");
    if (hb)
        *hb = '\0';
    char kind[16], name[16];
    if (!field(line, "kind", kind, sizeof kind))
        return;
    if (strcmp(kind, "start") == 0) { /* a new supervisor run: forget the old one */
        for (int i = 0; i < WEB_NPROCS; i++)
            procs[i].seen = false;
        return;
    }
    if (!field(line, "name", name, sizeof name))
        return;
    struct web_proc *p = NULL;
    for (int i = 0; i < WEB_NPROCS; i++)
        if (strcmp(procs[i].name, name) == 0)
            p = &procs[i];
    if (!p)
        return; /* the supervisor's own row, or a name this page doesn't show */
    long long ms = field_ll(line, "mono_ms", -1);
    if (strcmp(kind, "status") == 0) {
        if (!p->seen)
            p->how[0] = '\0';
        p->running = field_ll(line, "running", 0) == 1;
        p->up_s = field_ll(line, "up_s", 0);
        p->restarts = (unsigned)field_ll(line, "restarts", 0);
        p->restarting = !p->running && p->restarting;
    } else if (strcmp(kind, "exit") == 0) {
        char then[32] = "";
        p->running = false;
        if (!field(line, "how", p->how, sizeof p->how))
            p->how[0] = '\0';
        field(line, "then", then, sizeof then);
        p->restarting = strncmp(then, "restart", 7) == 0;
        p->up_s = field_ll(line, "up_s", 0);
    } else if (strcmp(kind, "restart") == 0) {
        p->running = true;
        p->restarting = false;
        p->up_s = 0;
        p->restarts = (unsigned)field_ll(line, "restart", p->restarts);
    } else {
        return; /* kind=hung: the exit line that follows says the rest */
    }
    p->seen = true;
    p->line_ms = ms;
}

bool web_procs_read(const char *dir, struct web_proc procs[WEB_NPROCS])
{
    static const char *const names[WEB_NPROCS] = {"pumpd", "hub", "sampler", "plantweb"};
    for (int i = 0; i < WEB_NPROCS; i++)
        procs[i] = (struct web_proc){.name = names[i]};
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", dir, CFG_STATUS_LOG_FILE) >= (int)sizeof path)
        return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    static char buf[CFG_WEB_PROC_TAIL_BYTES + 1];
    struct stat st;
    ssize_t got = -1;
    off_t off = 0;
    if (fstat(fd, &st) == 0) {
        off = st.st_size > CFG_WEB_PROC_TAIL_BYTES ? st.st_size - CFG_WEB_PROC_TAIL_BYTES : 0;
        got = pread(fd, buf, CFG_WEB_PROC_TAIL_BYTES, off);
    }
    close(fd);
    if (got < 0)
        return true; /* there, but unreadable: every row shows as not seen */
    buf[got] = '\0';
    char *line = buf;
    if (off > 0) { /* the first line is cut: skip it */
        char *nl = strchr(buf, '\n');
        line = nl ? nl + 1 : buf + got;
    }
    while (*line) {
        char *nl = strchr(line, '\n');
        if (!nl)
            break; /* a line still being written */
        *nl = '\0';
        proc_line(line, procs);
        line = nl + 1;
    }
    return true;
}
