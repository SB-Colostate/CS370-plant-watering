/* plantweb's page (webpage.h). */
#include "web/webpage.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "common/config.h"
#include "store/store.h"

/* ---------------------------------------------------------------- output buffer */

struct out {
    char *p;
    size_t n, len;
    bool full; /* something didn't fit: the page is not served */
};

static void put(struct out *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(struct out *o, const char *fmt, ...)
{
    if (o->full)
        return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(o->p + o->len, o->n - o->len, fmt, ap);
    va_end(ap);
    if (k < 0 || (size_t)k >= o->n - o->len)
        o->full = true;
    else
        o->len += (size_t)k;
}

/* Text that may hold <, >, & or " (the data dir path). */
static void put_esc(struct out *o, const char *s)
{
    for (; *s; s++) {
        switch (*s) {
        case '<': put(o, "&lt;"); break;
        case '>': put(o, "&gt;"); break;
        case '&': put(o, "&amp;"); break;
        case '"': put(o, "&quot;"); break;
        default: put(o, "%c", *s); break;
        }
    }
}

/* ---------------------------------------------------------------- what to say */

/* What each engine block means, for the BLOCKED banner. */
static const char *block_text(uint32_t bit)
{
    switch (bit) {
    case ENG_BLK_SOIL_STALE: return "no recent soil reading";
    case ENG_BLK_LEVEL_STALE: return "no recent tank reading";
    case ENG_BLK_LEVEL_NO_ECHO: return "tank sensor gets no echo";
    case ENG_BLK_SOIL_RAIL: return "soil probe reads 0 or full scale";
    case ENG_BLK_RESERVOIR_LOW: return "tank low, or not confirmed yet";
    case ENG_BLK_WARMUP: return "warming up after start";
    case ENG_BLK_RATE_LIMIT: return "watered less than the minimum interval ago";
    case ENG_BLK_DAILY_CAP: return "daily watering limit reached";
    case ENG_BLK_PUMP_UNAVAILABLE: return "pump controller (pumpd) not connected";
    default: return "unknown block";
    }
}

/* Age of a record from CLOCK_MONOTONIC, as plantctl status does. -1: from an earlier boot (the
 * monotonic clock restarted), so its age is unknown. */
static long long age_ms(const struct record *r, uint64_t now_ns)
{
    if (r->mono_ns > now_ns)
        return -1;
    return (long long)((now_ns - r->mono_ns) / 1000000u);
}

static bool fresh(const struct record *r, bool have, uint64_t now_ns)
{
    long long a = have ? age_ms(r, now_ns) : -1;
    return a >= 0 && a <= CFG_WEB_STALE_MS;
}

/* "3 s ago", "12 min ago", "5 h ago", "earlier boot". */
static void fmt_age(long long ms, char *buf, size_t n)
{
    if (ms < 0)
        snprintf(buf, n, "from an earlier boot");
    else if (ms < 60000)
        snprintf(buf, n, "%lld s ago", ms / 1000);
    else if (ms < 3600000)
        snprintf(buf, n, "%lld min ago", ms / 60000);
    else
        snprintf(buf, n, "%lld h ago", ms / 3600000);
}

/* Wall-clock time of a record, "2026-12-06 14:03". Only right once NTP has set the clock. */
static void fmt_wall(int64_t wall_s, char *buf, size_t n)
{
    time_t t = (time_t)wall_s;
    struct tm tm;
    if (!localtime_r(&t, &tm) || strftime(buf, n, "%Y-%m-%d %H:%M", &tm) == 0)
        snprintf(buf, n, "%lld", (long long)wall_s);
}

static const char *phase_text(int32_t phase)
{
    switch (phase) {
    case ENG_IDLE: return "idle: soil not dry";
    case ENG_DRY_DWELL: return "soil dry: waiting before watering";
    case ENG_START_REQUESTED: return "start requested, waiting for the pump";
    case ENG_WATERING: return "pump running";
    case ENG_VERIFYING: return "checking that the water arrived";
    case ENG_LOCKOUT: return "locked out";
    default: return "unknown phase";
    }
}

static const char *diag_text(int32_t d)
{
    switch (d) {
    case ENG_DIAG_OK: return "water arrived: tank dropped and soil got wetter";
    case ENG_DIAG_PUMP_NO_FLOW: return "neither the tank nor the soil changed";
    case ENG_DIAG_LEAK_OR_PROBE_OUT: return "tank dropped but the soil didn't get wetter";
    case ENG_DIAG_LEVEL_NOT_TRACKING: return "soil got wetter but the tank didn't drop";
    case ENG_DIAG_INCONCLUSIVE: return "changes too small to call";
    case ENG_DIAG_CHANNELING: return "channeling";
    case ENG_DIAG_CANCELLED: return "cancelled before the pump ran";
    default: return "unknown diagnosis";
    }
}

/* ---------------------------------------------------------------- the banner */

/* The banner, most serious first. Green OK only when everything says so: a hub running, no
 * lockout, a BLOCKS record of 0 since its START, and both sensors fresh. */
static void banner(struct out *o, const struct webstate *ws, uint64_t now_ns)
{
    int hub = store_locked(ws->dir);
    struct web_engine en;
    webstate_engine(ws, hub, &en);
    bool watering = en.in_progress ||
                    (ws->have_phase && (ws->phase.value == ENG_START_REQUESTED || ws->phase.value == ENG_WATERING));
    char when[32];

    if (ws->fd < 0) {
        put(o, "<section class=\"banner blocked\"><h1>BLOCKED</h1><p>No log yet in ");
        put_esc(o, ws->dir);
        put(o, " (has the hub run?)</p></section>\n");
    } else if (!webstate_caught_up(ws)) {
        put(o, "<section class=\"banner blocked\"><h1>BLOCKED</h1><p>Status not known yet: reading "
               "the log, %u of %u records.</p></section>\n", ws->next, ws->total);
    } else if (en.unknown) {
        put(o, "<section class=\"banner blocked\"><h1>BLOCKED</h1><p>Engine settings invalid: "
               "state unknown.</p></section>\n");
    } else if (en.locked) {
        put(o, "<section class=\"banner locked\"><h1>LOCKED OUT</h1><p><b>%s</b>", eng_lock_name(en.why));
        if (ws->have_lock && ws->lock.value == (int32_t)en.why) {
            fmt_wall(ws->lock.wall_s, when, sizeof when);
            put(o, " since %s", when);
        } else if (en.derived) {
            put(o, " (rebuilt from the log)");
        }
        put(o, "</p><p>No watering until a person checks the plant and runs "
               "<code>plantctl ack %s</code></p></section>\n", eng_lock_name(en.why));
    } else if (hub != 1) {
        put(o, "<section class=\"banner blocked\"><h1>BLOCKED</h1><p>The hub is not running: "
               "nothing reads the sensors or waters.</p></section>\n");
    } else if (watering) {
        put(o, "<section class=\"banner water\"><h1>WATERING</h1><p>%s</p></section>\n",
            ws->have_phase ? phase_text(ws->phase.value) : "watering in progress");
    } else if (ws->have_blocks && ws->blocks.value != 0) {
        put(o, "<section class=\"banner blocked\"><h1>BLOCKED</h1><ul>");
        for (unsigned i = 0; i < 32; i++)
            if ((uint32_t)ws->blocks.value & (1u << i))
                put(o, "<li>%s <small>%s</small></li>", block_text(1u << i), eng_block_name(1u << i));
        put(o, "</ul></section>\n");
    } else if (!ws->have_blocks) {
        put(o, "<section class=\"banner blocked\"><h1>BLOCKED</h1><p>The engine hasn't logged its "
               "state since the hub started.</p></section>\n");
    } else if (!fresh(&ws->soil, ws->have_soil, now_ns) || !fresh(&ws->level, ws->have_level, now_ns)) {
        put(o, "<section class=\"banner blocked\"><h1>BLOCKED</h1><p>Sensor readings are older "
               "than %d s.</p></section>\n", CFG_WEB_STALE_MS / 1000);
    } else {
        put(o, "<section class=\"banner ok\"><h1>OK</h1><p>%s</p></section>\n",
            ws->have_phase ? phase_text(ws->phase.value) : "no phase logged yet");
    }
}

/* ---------------------------------------------------------------- the cards */

static void sensor_card(struct out *o, const char *title, const struct record *r, bool have,
                        uint64_t now_ns)
{
    char age[32];
    bool ok = fresh(r, have, now_ns);
    put(o, "<section class=\"card%s\"><h2>%s%s</h2>", ok ? "" : " stale", title,
        ok ? "" : " <span class=\"tag\">stale</span>");
    if (!have) {
        put(o, "<div class=\"big\">&ndash;</div><p class=\"small\">no samples</p></section>\n");
        return;
    }
    fmt_age(age_ms(r, now_ns), age, sizeof age);
    if (r->sensor_id == SENSOR_LEVEL && (r->flags & REC_F_NO_ECHO))
        put(o, "<div class=\"big\">no echo</div>");
    else if (r->sensor_id == SENSOR_LEVEL)
        put(o, "<div class=\"big\">%d.%d <span class=\"unit\">cm to the water</span></div>",
            r->value / 10, r->value % 10);
    else
        put(o, "<div class=\"big\">%d <span class=\"unit\">raw, 0&ndash;1023</span></div>", r->value);
    put(o, "<p class=\"small\">%s</p></section>\n", age);
}

/* The last watering: when, the dose asked for, and how it was judged. */
static void watering_card(struct out *o, const struct webstate *ws, uint64_t now_ns)
{
    char when[32], age[32];
    put(o, "<section class=\"card\"><h2>Last watering</h2>");
    if (!ws->have_intent) {
        put(o, "<div class=\"big\">none yet</div></section>\n");
        return;
    }
    fmt_wall(ws->intent.wall_s, when, sizeof when);
    fmt_age(age_ms(&ws->intent, now_ns), age, sizeof age);
    put(o, "<div class=\"big\">%d.%d s <span class=\"unit\">dose asked for</span></div>"
           "<p class=\"small\">%s, %s</p>", ws->intent.value / 1000, ws->intent.value % 1000 / 100,
        when, age);
    if (!ws->have_result)
        put(o, "<p>No result yet.</p>");
    else if (REC_EVENT_KIND(ws->result.flags) == REC_EV_DIAG)
        put(o, "<p><b>%s</b>: %s</p>", eng_diag_name((enum eng_diag)ws->result.value),
            diag_text(ws->result.value));
    else
        put(o, "<p><b>LOCKOUT %s</b></p>", eng_lock_name((enum eng_lock)ws->result.value));
    put(o, "</section>\n");
}

/* One row per process, from plant.log. Uptime is counted on from the line it came from, since
 * the supervisor writes status lines only every CFG_STATUS_PERIOD_MS. */
static void procs_card(struct out *o, const struct webstate *ws, uint64_t now_ns)
{
    struct web_proc procs[WEB_NPROCS];
    bool have = web_procs_read(ws->dir, procs);
    long long now_ms = (long long)(now_ns / 1000000u);
    put(o, "<section class=\"card wide\"><h2>Processes</h2>");
    if (!have) {
        put(o, "<p class=\"small\">No %s: not started by the supervisor.</p></section>\n",
            CFG_STATUS_LOG_FILE);
        return;
    }
    put(o, "<table><tr><th>Process</th><th>State</th><th>Up</th><th>Restarts</th><th class=\"asof\">As of</th></tr>");
    for (int i = 0; i < WEB_NPROCS; i++) {
        const struct web_proc *p = &procs[i];
        if (!p->seen) {
            put(o, "<tr><td>%s</td><td colspan=\"4\">not in %s</td></tr>", p->name, CFG_STATUS_LOG_FILE);
            continue;
        }
        long long ago = p->line_ms >= 0 && p->line_ms <= now_ms ? now_ms - p->line_ms : -1;
        char up[32] = "&ndash;", asof[32];
        if (p->running) {
            long long s = p->up_s + (ago > 0 ? ago / 1000 : 0);
            if (s < 60)
                snprintf(up, sizeof up, "%lld s", s);
            else if (s < 3600)
                snprintf(up, sizeof up, "%lld min", s / 60);
            else
                snprintf(up, sizeof up, "%lld h %lld m", s / 3600, s % 3600 / 60);
        }
        fmt_age(ago, asof, sizeof asof);
        /* Status lines come only every CFG_STATUS_PERIOD_MS: a row is stale after two of them. */
        bool old = ago < 0 || ago > 2LL * CFG_STATUS_PERIOD_MS;
        put(o, "<tr%s><td>%s</td><td>", old ? " class=\"stale\"" : "", p->name);
        if (p->running)
            put(o, "<span class=\"dot on\"></span>running");
        else
            put(o, "<span class=\"dot off\"></span>%s%s%s", p->how[0] ? "exited " : "stopped", p->how,
                p->restarting ? ", restarting" : "");
        put(o, "</td><td>%s</td><td>%u</td><td class=\"asof\">%s</td></tr>", up, p->restarts, asof);
    }
    put(o, "</table></section>\n");
}

static const char style[] =
    ":root{color-scheme:dark}"
    "body{margin:0;padding:16px;background:#0f1216;color:#e6edf3;"
    "font:16px/1.45 system-ui,-apple-system,\"Segoe UI\",Roboto,sans-serif}"
    "main{max-width:1100px;margin:0 auto}"
    /* One column on a phone, two or three on a wide screen; banner and processes span them all. */
    ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,300px),1fr));gap:12px}"
    ".banner,.wide{grid-column:1/-1}"
    ".banner{border-radius:16px;padding:18px 22px}"
    ".banner h1{margin:0;font-size:clamp(1.8rem,7vw,2.4rem);letter-spacing:.03em}"
    ".banner p,.banner ul{margin:.35rem 0 0}.banner ul{padding-left:1.2rem}"
    ".banner small{opacity:.7}"
    ".ok{background:#1a7f37}.water{background:#1f6feb}"
    ".blocked{background:#d4a72c;color:#1f1700}.locked{background:#cf222e}"
    ".card{background:#1b2027;border:1px solid #2d333b;border-radius:16px;padding:16px 20px}"
    ".card h2{margin:0 0 .4rem;font-size:.8rem;text-transform:uppercase;letter-spacing:.09em;"
    "color:#9ba7b4}"
    ".big{font-size:clamp(2.1rem,9vw,2.8rem);font-weight:650;line-height:1.15}"
    ".unit{font-size:1rem;font-weight:400;color:#9ba7b4}"
    ".small{margin:.3rem 0 0;color:#9ba7b4;font-size:.9rem}"
    "table{width:100%;border-collapse:collapse;font-size:.95rem}"
    "th{text-align:left;font-weight:500;color:#9ba7b4;padding:4px 8px 4px 0}"
    "td{padding:6px 8px 6px 0;border-top:1px solid #2d333b}th,td{white-space:nowrap}"
    /* On a phone the age column goes (a stale row is grey anyway), so the table fits. */
    "@media(max-width:480px){.asof{display:none}}"
    ".dot{display:inline-block;width:.6em;height:.6em;border-radius:50%;margin-right:.4em}"
    ".on{background:#3fb950}.off{background:#f85149}"
    /* Stale data: grey, so an old number is never read as current. */
    ".stale,.stale .big,.stale .unit{color:#6e7681}.card.stale{border-style:dashed}"
    ".tag{font-size:.7rem;border:1px solid #6e7681;border-radius:999px;padding:0 .5em;margin-left:.4em;"
    "text-transform:none;letter-spacing:0}"
    "footer{color:#7d8590;font-size:.85rem;padding:14px 4px}";

size_t web_render(char *buf, size_t n, const struct webstate *ws)
{
    struct out o = {.p = buf, .n = n};
    uint64_t now_ns = web_mono_ns();
    put(&o, "<!DOCTYPE html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">"
            "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
            "<meta http-equiv=\"refresh\" content=\"%d\"><title>Plant</title><style>%s</style>"
            "</head>\n<body><main><div class=\"grid\">\n", CFG_WEB_REFRESH_S, style);
    banner(&o, ws, now_ns);
    sensor_card(&o, "Soil", &ws->soil, ws->have_soil, now_ns);
    sensor_card(&o, "Tank", &ws->level, ws->have_level, now_ns);
    watering_card(&o, ws, now_ns);
    procs_card(&o, ws, now_ns);

    char updated[32];
    time_t t = time(NULL);
    struct tm tm;
    if (!localtime_r(&t, &tm) || strftime(updated, sizeof updated, "%Y-%m-%d %H:%M:%S", &tm) == 0)
        snprintf(updated, sizeof updated, "?");
    put(&o, "</div>\n<footer>Pump <b>SIMULATED</b> &middot; updated %s &middot; refreshes every %d s "
            "&middot; read-only</footer>\n</main></body></html>\n", updated, CFG_WEB_REFRESH_S);
    return o.full ? 0 : o.len;
}
