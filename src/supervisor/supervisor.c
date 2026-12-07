/* supervisor (owner: Jim): mechanism E.
 *
 *   supervisor [-d DIR] [-t] [--web-port N] --sim
 *
 * --sim is required: it is passed to pumpd, whose SIMULATED relay is the only backend so far.
 * DIR defaults to ~/plant-data and is passed to every child as -d DIR.
 * Children, started in this order: pumpd, hub, sampler, plantweb (the read-only status page, on
 * port N, default CFG_WEB_PORT).
 * -t is for TESTS ONLY: short restart backoff, start wait and heartbeat timeouts (CFG_TEST_* in
 * config.h).
 *
 * THE SUPERVISOR NEVER TOUCHES THE PUMP OR ANY GPIO. pumpd is the only process that drives the
 * relay. If pumpd dies or hangs, the backstop is pumpd's own OFF at its next start plus a relay
 * wired to go OFF when its pin isn't driven (docs/pumpd.md, "Signals and exit codes"), not code
 * here. SIMULATED only (pumpd's --sim relay); the hub talks to pumpd and never touches the relay.
 *
 * A child that exits is restarted after a backoff delay (src/supervisor/backoff.c): 1 s,
 * doubling to 60 s, back to 1 s after a child has run CFG_STABLE_UPTIME_MS. A child that stops
 * sending heartbeats is killed and restarted the same way (watchdog()).
 *
 * Logging: each child's stderr is a pipe to the supervisor, which writes every line on its own
 * stderr as "<local time to the ms> [<child>] <line>"; its own lines use [supervisor]. The time
 * is CLOCK_REALTIME: the Pi 3 has no RTC, so it is only right once NTP (or a person) has set the
 * clock after boot.
 *
 * Children are reaped with waitpid(WNOHANG) when SIGCHLD arrives. SIGCHLD is blocked and read
 * from a signalfd in the same poll() as the stderr pipes: no handler code, no async-signal-safety
 * or EINTR to worry about. A blocked mask survives execv, so each child restores the original
 * mask before exec; otherwise its own signal handlers would never run.
 * How each child exited is logged with the names in common/exitcodes.h, or the signal.
 *
 * SIGTERM / SIGINT: pending restarts are cancelled and nothing is restarted from then on.
 * SIGTERM to every child, keep printing their output and reaping them for up to
 * CFG_STOP_GRACE_MS, SIGKILL whatever is left, then exit 0.
 * Exit: 0 after a stop; 1 bad arguments; 2 a system call failed
 * at startup (the children already started are stopped the same way first).
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "common/config.h"
#include "common/exitcodes.h"
#include "common/heartbeat.h"
#include "common/paths.h"
#include "pumpd/pumpmsg.h"
#include "supervisor/backoff.h"
#include "supervisor/procstat.h"
#include "supervisor/sockready.h"

static char dir[PATH_MAX];

#ifndef GIT_REV
#define GIT_REV "unknown" /* the Makefile passes the commit; see $(OBJ)/gitrev there */
#endif

static bool test_timings; /* -t given: every CFG_TEST_* value below is in use. TESTS ONLY */
/* Restart backoff (DESIGN §2). -t swaps in the CFG_TEST_* values: TESTS ONLY. */
static uint32_t backoff_min_ms = CFG_BACKOFF_MIN_MS;
static uint32_t backoff_max_ms = CFG_BACKOFF_MAX_MS;
static uint32_t stable_uptime_ms = CFG_STABLE_UPTIME_MS;
/* Heartbeat watchdog: no first heartbeat within hb_startup_ms of a start, or no heartbeat for
 * hb_timeout_ms after that, and the child is killed as HUNG. */
static uint32_t hb_startup_ms = CFG_HEARTBEAT_STARTUP_MS;
static uint32_t hb_timeout_ms = CFG_HEARTBEAT_TIMEOUT_MS;
/* How long a first start waits for a socket before it says so (it keeps waiting). */
static uint32_t start_wait_ms = CFG_START_WAIT_MS;

/* Set by SIGTERM/SIGINT (or a startup failure). From then on nothing is (re)started. */
static bool stopping;
static int64_t stop_deadline_ms;

#define ARGS_MAX 6       /* arguments after argv[0], at most */
#define SUP_LINE_MAX 512 /* a longer line from a child is printed in pieces */
/* Every child gets the write end of its own heartbeat pipe as this fd, and --heartbeat-fd 3. */
#define HB_CHILD_FD 3
#define HB_CHILD_FD_STR "3"

/* The children, started in this order: pumpd first, so the relay is OFF before the hub runs
 * (docs/pumpd.md, "Start order"); plantweb, the read-only status page (docs/plantweb.md), last:
 * it needs no socket and nothing needs it. "DIR" in args stands for the data dir, "PORT" for
 * plantweb's TCP port (--web-port, default CFG_WEB_PORT).
 * Only the FIRST start is ordered: a child's first start waits until the socket it names in
 * waits_for (bound by the child before it) is ready. A restart never waits, and a child dying
 * never restarts another: the hub reconnects to a restarted pumpd by itself (docs/pumpd.md). */
struct child {
    const char *name;               /* binary name, next to the supervisor's own */
    const char *args[ARGS_MAX + 1]; /* NULL-terminated */
    const char *waits_for;          /* socket file in DIR, or NULL: start at once */
    bool need_listen;               /* waits_for must be listening, not just bound */
    char wait_path[PATH_MAX];       /* DIR/waits_for, built exactly as the binding child does */
    char path[PATH_MAX];
    char *argv[ARGS_MAX + 2];
    pid_t pid;              /* 0: not running */
    int err_fd;             /* read end of the child's stderr pipe; -1: closed */
    int hb_fd;              /* read end of its heartbeat pipe (--heartbeat-fd); -1: closed */
    char hb_buf[HB_LINE_MAX]; /* heartbeat line not finished yet */
    size_t hb_len;
    bool hb_skip;             /* dropping the rest of an overlong line */
    char hb_last[HB_LINE_MAX]; /* latest complete heartbeat line, without newline; "" if none */
    int64_t hb_last_ms;        /* CLOCK_MONOTONIC when it arrived; 0: none since this start */
    bool hung;                 /* killed as HUNG, not reaped yet */
    char buf[SUP_LINE_MAX]; /* start of a line not finished yet */
    size_t len;
    int64_t started_ms;    /* CLOCK_MONOTONIC when it was last started */
    int64_t restart_at_ms; /* CLOCK_MONOTONIC; 0: no restart pending */
    unsigned restarts;     /* restarts so far */
    struct backoff bo;     /* its restart delays */
};

static char web_port[8]; /* plantweb's port, as its -p argument */

static struct child kids[] = {
    {.name = "pumpd", .args = {"--sim", "-d", "DIR", "--heartbeat-fd", HB_CHILD_FD_STR},
     .err_fd = -1, .hb_fd = -1},
    {.name = "hub", .args = {"-d", "DIR", "--heartbeat-fd", HB_CHILD_FD_STR}, .waits_for = PUMPD_SOCK_FILE,
     .need_listen = true /* seqpacket */, .err_fd = -1, .hb_fd = -1},
    {.name = "sampler", .args = {"-d", "DIR", "--heartbeat-fd", HB_CHILD_FD_STR}, .waits_for = CFG_SOCK_FILE,
     .need_listen = false /* datagram: bound is ready */, .err_fd = -1, .hb_fd = -1},
    {.name = "plantweb", .args = {"-d", "DIR", "--heartbeat-fd", HB_CHILD_FD_STR, "-p", "PORT"},
     .err_fd = -1, .hb_fd = -1},
};
#define NKIDS (sizeof kids / sizeof kids[0])

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* One line on our stderr: "<time> [name] text". A single write, so lines don't mix. */
/* Local wall time to the ms, "YYYY-MM-DDTHH:MM:SS.mmm", or "?". */
static void wall_stamp(char *stamp, size_t size)
{
    struct timespec ts;
    struct tm tm;
    snprintf(stamp, size, "?");
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0 && localtime_r(&ts.tv_sec, &tm)) {
        size_t n = strftime(stamp, size, "%Y-%m-%dT%H:%M:%S", &tm);
        snprintf(stamp + n, size - n, ".%03ld", ts.tv_nsec / 1000000);
    }
}

static void emit(const char *name, const char *text, size_t len)
{
    char stamp[32];
    wall_stamp(stamp, sizeof stamp);
    char out[SUP_LINE_MAX + 64];
    int n = snprintf(out, sizeof out, "%s [%s] %.*s\n", stamp, name, (int)len, text);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof out) { /* can't happen with these sizes; keep the newline anyway */
        n = (int)sizeof out - 1;
        out[n - 1] = '\n';
    }
    ssize_t w = write(STDERR_FILENO, out, (size_t)n);
    (void)w; /* nowhere left to report a failed write to stderr */
}

static void sup_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void soak_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void soak_exit(const struct child *c, int status, int64_t now, const char *then);
static void sup_log(const char *fmt, ...)
{
    char line[SUP_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    emit("supervisor", line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
}

/* Fill in each child's path and argv. The binaries are found next to the supervisor's own
 * (/proc/self/exe), so build/bin/supervisor runs build/bin/pumpd. Returns 0 or -1. */
static int setup_children(void)
{
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n < 0) {
        sup_log("readlink /proc/self/exe: %s", strerror(errno));
        return -1;
    }
    self[n] = '\0';
    char *slash = strrchr(self, '/');
    if (!slash)
        return -1;
    *slash = '\0';

    for (size_t i = 0; i < NKIDS; i++) {
        struct child *c = &kids[i];
        int len = snprintf(c->path, sizeof c->path, "%s/%s", self, c->name);
        if (len < 0 || (size_t)len >= sizeof c->path) {
            sup_log("path to %s too long", c->name);
            return -1;
        }
        size_t a = 0;
        c->argv[a++] = c->path;
        for (size_t j = 0; c->args[j]; j++)
            c->argv[a++] = strcmp(c->args[j], "DIR") == 0    ? dir
                           : strcmp(c->args[j], "PORT") == 0 ? web_port
                                                             : (char *)c->args[j];
        c->argv[a] = NULL;
        if (c->waits_for) {
            /* pumpd and the hub bind "%s/%s" with the same DIR string */
            len = snprintf(c->wait_path, sizeof c->wait_path, "%s/%s", dir, c->waits_for);
            if (len < 0 || (size_t)len >= sizeof c->wait_path) {
                sup_log("path to %s too long", c->waits_for);
                return -1;
            }
        }
        backoff_init(&c->bo, backoff_min_ms, backoff_max_ms, stable_uptime_ms);
    }
    return 0;
}

/* Exit code of a child whose execv failed (shell convention). */
#define EXIT_EXEC_FAILED 127

static sigset_t orig_mask; /* the mask we started with; children get it back before exec */

/* fork + execv one child, its stderr going to a new pipe and the write end of a second pipe
 * passed as fd HB_CHILD_FD for its heartbeat. Every other fd the supervisor holds is O_CLOEXEC,
 * so the child starts with only 0, 1, 2 and 3. Returns 0, or -1 (logged). */
static int spawn(struct child *c)
{
    int p[2], h[2];
    if (pipe2(p, O_CLOEXEC) < 0) {
        sup_log("pipe for %s: %s", c->name, strerror(errno));
        return -1;
    }
    if (pipe2(h, O_CLOEXEC) < 0) {
        sup_log("heartbeat pipe for %s: %s", c->name, strerror(errno));
        close(p[0]);
        close(p[1]);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        sup_log("fork for %s: %s", c->name, strerror(errno));
        close(p[0]);
        close(p[1]);
        close(h[0]);
        close(h[1]);
        return -1;
    }
    if (pid == 0) {
        sigprocmask(SIG_SETMASK, &orig_mask, NULL);
        if (dup2(p[1], STDERR_FILENO) < 0) /* dup2 clears O_CLOEXEC on fd 2 */
            _exit(EXIT_EXEC_FAILED);
        /* The heartbeat write end becomes fd 3, the only other fd that survives execv. If the
         * pipe already is fd 3, dup2(3, 3) would leave O_CLOEXEC set: clear it instead. Anything
         * else at fd 3 is one of our O_CLOEXEC fds (p[1] is already copied to 2). */
        if (h[1] == HB_CHILD_FD ? fcntl(h[1], F_SETFD, 0) < 0 : dup2(h[1], HB_CHILD_FD) < 0)
            _exit(EXIT_EXEC_FAILED);
        execv(c->path, c->argv);
        dprintf(STDERR_FILENO, "exec %s: %s\n", c->path, strerror(errno));
        _exit(EXIT_EXEC_FAILED);
    }
    close(p[1]);
    close(h[1]); /* only the child holds the write end, so its death closes the pipe */
    /* Only our end is non-blocking: the child's stderr stays a normal blocking pipe. */
    int fl = fcntl(p[0], F_GETFL);
    if (fl < 0 || fcntl(p[0], F_SETFL, fl | O_NONBLOCK) < 0)
        sup_log("O_NONBLOCK on %s's stderr: %s", c->name, strerror(errno));
    fl = fcntl(h[0], F_GETFL);
    if (fl < 0 || fcntl(h[0], F_SETFL, fl | O_NONBLOCK) < 0)
        sup_log("O_NONBLOCK on %s's heartbeat pipe: %s", c->name, strerror(errno));
    c->pid = pid;
    c->err_fd = p[0];
    c->hb_fd = h[0];
    c->hb_len = 0;
    c->hb_skip = false;
    c->hb_last[0] = '\0';
    c->hb_last_ms = 0;
    c->hung = false;
    c->len = 0;
    c->started_ms = now_ms();
    sup_log("started %s pid %ld", c->name, (long)pid);
    return 0;
}

/* Print every complete line the child has written; at EOF, also the unfinished rest. */
static void read_child(struct child *c)
{
    for (;;) {
        ssize_t r = read(c->err_fd, c->buf + c->len, sizeof c->buf - c->len);
        if (r > 0) {
            c->len += (size_t)r;
            char *nl;
            while ((nl = memchr(c->buf, '\n', c->len)) != NULL) {
                size_t line = (size_t)(nl - c->buf);
                emit(c->name, c->buf, line);
                c->len -= line + 1;
                memmove(c->buf, nl + 1, c->len);
            }
            if (c->len == sizeof c->buf) { /* no newline in SUP_LINE_MAX bytes */
                emit(c->name, c->buf, c->len);
                c->len = 0;
            }
            continue;
        }
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (r < 0)
            sup_log("read %s's stderr: %s", c->name, strerror(errno));
        if (c->len > 0)
            emit(c->name, c->buf, c->len);
        c->len = 0;
        close(c->err_fd);
        c->err_fd = -1;
        return;
    }
}

static const char *exit_name(int code)
{
    switch (code) {
    case EXIT_OK: return "EXIT_OK";
    case EXIT_USAGE: return "EXIT_USAGE";
    case EXIT_SYSERR: return "EXIT_SYSERR";
    case EXIT_DEVICE: return "EXIT_DEVICE";
    case EXIT_CORRUPT: return "EXIT_CORRUPT";
    case EXIT_EXEC_FAILED: return "exec failed";
    default: return "unknown code";
    }
}

/* "<name> (pid N) exited 3 (EXIT_DEVICE)<then>", or "... killed by signal 9 (SIGKILL)<then>". */
static void log_exit(const struct child *c, int status, const char *then)
{
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        sup_log("%s (pid %ld) exited %d (%s)%s", c->name, (long)c->pid, code, exit_name(code), then);
    } else if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        const char *abbrev = sigabbrev_np(sig);
        sup_log("%s (pid %ld) killed by signal %d (SIG%s)%s", c->name, (long)c->pid, sig,
                abbrev ? abbrev : "?", then);
    }
}

/* Read every heartbeat line the child has written and keep the latest. Heartbeat lines are
 * never printed: they would bury the children's stderr under one line a second each. Lines are
 * at most HB_LINE_MAX (heartbeat.h); a longer one is dropped. At EOF the pipe is closed. */
static void read_heartbeat(struct child *c)
{
    char buf[1024];
    for (;;) {
        ssize_t r = read(c->hb_fd, buf, sizeof buf);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (r <= 0) {
            if (r < 0)
                sup_log("read %s's heartbeat pipe: %s", c->name, strerror(errno));
            close(c->hb_fd);
            c->hb_fd = -1;
            return;
        }
        for (ssize_t i = 0; i < r; i++) {
            if (buf[i] == '\n') {
                if (!c->hb_skip) {
                    memcpy(c->hb_last, c->hb_buf, c->hb_len);
                    c->hb_last[c->hb_len] = '\0';
                    c->hb_last_ms = now_ms();
                }
                c->hb_len = 0;
                c->hb_skip = false;
            } else if (c->hb_skip) {
                continue;
            } else if (c->hb_len < sizeof c->hb_buf - 1) {
                c->hb_buf[c->hb_len++] = buf[i];
            } else {
                c->hb_len = 0;
                c->hb_skip = true;
            }
        }
    }
}

/* Read what is left in a child's pipe and close it, and its heartbeat pipe. */
static void close_pipe(struct child *c)
{
    if (c->hb_fd >= 0) {
        read_heartbeat(c);
    }
    if (c->hb_fd >= 0) {
        close(c->hb_fd);
        c->hb_fd = -1;
    }
    if (c->err_fd < 0)
        return;
    read_child(c);
    if (c->err_fd >= 0) { /* someone else still holds the write end: stop reading anyway */
        if (c->len > 0)
            emit(c->name, c->buf, c->len);
        c->len = 0;
        close(c->err_fd);
        c->err_fd = -1;
    }
}

/* Reap every child that has exited, without blocking. Its last stderr lines are printed before
 * the line saying how it exited. Returns how many children are still running. */
static size_t reap(void)
{
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (size_t i = 0; i < NKIDS; i++) {
            struct child *c = &kids[i];
            if (c->pid != pid)
                continue;
            close_pipe(c);
            if (stopping) {
                log_exit(c, status, "; not restarted (stopping)");
                soak_exit(c, status, now_ms(), "stopping");
                c->pid = 0;
                continue;
            }
            int64_t now = now_ms();
            uint32_t delay = backoff_next(&c->bo, (uint64_t)(now - c->started_ms));
            char then[64];
            snprintf(then, sizeof then, "; restart #%u in %u ms", c->restarts + 1, delay);
            log_exit(c, status, then);
            char soak_then[32];
            snprintf(soak_then, sizeof soak_then, "restart_in_ms:%u", delay);
            soak_exit(c, status, now, soak_then);
            c->restart_at_ms = now + delay; /* never slept on: see poll_timeout() */
            c->pid = 0;
        }
    }
    size_t running = 0;
    for (size_t i = 0; i < NKIDS; i++)
        running += kids[i].pid > 0;
    return running;
}

/* How long poll() may wait: until the earliest pending restart, or the stop deadline while
 * stopping. -1 if there is nothing to wait for. A pending restart never blocks the loop: other
 * children keep having their stderr read and being reaped while it waits. */
static int poll_timeout(int64_t now, bool stopping_now, int64_t stop_deadline)
{
    int64_t due = stopping_now ? stop_deadline : INT64_MAX;
    for (size_t i = 0; i < NKIDS; i++)
        if (kids[i].restart_at_ms && kids[i].restart_at_ms < due)
            due = kids[i].restart_at_ms;
    if (due == INT64_MAX)
        return -1;
    return due <= now ? 0 : (int)(due - now);
}

/* The soak log, DIR/plant.log: one key=value line per record, for the 48 h soak (EVALUATION.md
 * §2). Every line starts "t=<wall time> mono_ms=<CLOCK_MONOTONIC ms> kind=..."; t is only right
 * once NTP has set the clock (no RTC on the Pi 3), mono_ms orders lines and measures intervals
 * across clock jumps. A child's heartbeat line is copied as is at the end, after "hb=", so
 * everything after "hb=" is that line.
 * No rotation: 4 lines a minute for 48 h is about 2 MB. Opened O_APPEND, one write() per line,
 * so lines never mix. If opening or writing fails, that is said once on stderr and the soak log
 * is skipped from then on; it never stops the supervisor. */
static int soak_fd = -1;
static bool soak_failed;      /* the failure has been reported */
static int64_t sup_started_ms; /* the supervisor's own start, for its up_s */
static uint32_t status_period_ms = CFG_STATUS_PERIOD_MS;
static int64_t next_status_ms;

static void soak_fail(const char *what)
{
    if (!soak_failed)
        sup_log("soak log %s/%s: %s failed: %s; no soak log from now on (supervision goes on)",
                dir, CFG_STATUS_LOG_FILE, what, strerror(errno));
    soak_failed = true;
    if (soak_fd >= 0)
        close(soak_fd);
    soak_fd = -1;
}

static void soak_open(void)
{
    char path[PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/%s", dir, CFG_STATUS_LOG_FILE);
    if (n < 0 || (size_t)n >= sizeof path) {
        errno = ENAMETOOLONG;
        soak_fail("open");
        return;
    }
    /* The supervisor opens plant.log before any child runs, so on a fresh data dir nobody has
     * created it yet (pumpd and the store would, later). Same mode as theirs. */
    if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
        soak_fail("mkdir");
        return;
    }
    soak_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (soak_fd < 0)
        soak_fail("open");
}

static void soak_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void soak_line(const char *fmt, ...)
{
    if (soak_fd < 0)
        return;
    char line[SUP_LINE_MAX + HB_LINE_MAX];
    char stamp[32];
    wall_stamp(stamp, sizeof stamp);
    int n = snprintf(line, sizeof line, "t=%s mono_ms=%lld ", stamp, (long long)now_ms());
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (m < 0)
        return;
    size_t len = (size_t)n + ((size_t)m < sizeof line - (size_t)n - 1 ? (size_t)m : sizeof line - (size_t)n - 2);
    line[len++] = '\n';
    ssize_t w = write(soak_fd, line, len);
    if (w != (ssize_t)len) {
        if (w >= 0)
            errno = EIO; /* short write: can't happen on a regular file unless the disk is full */
        soak_fail("write");
    }
}

/* "kind=exit": how child c ended (status from waitpid) and what happens next. */
static void soak_exit(const struct child *c, int status, int64_t now, const char *then)
{
    char how[32] = "unknown";
    if (WIFEXITED(status))
        snprintf(how, sizeof how, "exited:%d", WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
        snprintf(how, sizeof how, "signal:%d", WTERMSIG(status));
    soak_line("kind=exit name=%s pid=%ld up_s=%lld how=%s hung=%d then=%s", c->name, (long)c->pid,
              (long long)((now - c->started_ms) / 1000), how, c->hung ? 1 : 0, then);
}

/* One status line for every child and for the supervisor itself. */
static void soak_status(int64_t now)
{
    long ticks_per_s = sysconf(_SC_CLK_TCK);
    if (ticks_per_s <= 0)
        ticks_per_s = 100;
    for (size_t i = 0; i < NKIDS; i++) {
        const struct child *c = &kids[i];
        if (c->pid <= 0) {
            soak_line("kind=status name=%s pid=0 running=0 restarts=%u", c->name, c->restarts);
            continue;
        }
        int64_t ticks = proc_read_cpu_ticks(c->pid);
        soak_line("kind=status name=%s pid=%ld running=1 up_s=%lld restarts=%u rss_kb=%ld "
                  "cpu_ms=%lld hb_age_ms=%lld hb=%s",
                  c->name, (long)c->pid, (long long)((now - c->started_ms) / 1000), c->restarts,
                  proc_read_rss_kb(c->pid), ticks < 0 ? -1LL : (long long)(ticks * 1000 / ticks_per_s),
                  c->hb_last_ms ? (long long)(now - c->hb_last_ms) : -1LL, c->hb_last);
    }
    int64_t ticks = proc_read_cpu_ticks(getpid());
    soak_line("kind=status name=supervisor pid=%ld running=1 up_s=%lld restarts=0 rss_kb=%ld cpu_ms=%lld",
              (long)getpid(), (long long)((now - sup_started_ms) / 1000), proc_read_rss_kb(getpid()),
              ticks < 0 ? -1LL : (long long)(ticks * 1000 / ticks_per_s));
}

/* When child c is due a heartbeat: hb_startup_ms after its start until its first one (the
 * hub's first one comes only after its log replay), then hb_timeout_ms after the last one. */
static int64_t hb_deadline(const struct child *c)
{
    return c->hb_last_ms ? c->hb_last_ms + hb_timeout_ms : c->started_ms + hb_startup_ms;
}

/* SIGKILL every running child that missed its heartbeat deadline. The kill is reaped like any
 * other exit, so the restart backoff handles it. The log line carries the last heartbeat and
 * how long ago it came, so a kill can be told apart from a slow but working child (e.g. the
 * hub's max_sync_us climbing on a slow SD card). Not called while stopping. */
static void watchdog(int64_t now)
{
    for (size_t i = 0; i < NKIDS; i++) {
        struct child *c = &kids[i];
        if (c->pid <= 0 || c->hung || now < hb_deadline(c))
            continue;
        soak_line("kind=hung name=%s pid=%ld silent_ms=%lld hb_age_ms=%lld hb=%s", c->name,
                  (long)c->pid, (long long)(now - (c->hb_last_ms ? c->hb_last_ms : c->started_ms)),
                  c->hb_last_ms ? (long long)(now - c->hb_last_ms) : -1LL, c->hb_last);
        if (c->hb_last_ms)
            sup_log("%s HUNG (no heartbeat for %lld ms) -> SIGKILL; last heartbeat %lld ms ago: %s",
                    c->name, (long long)(now - c->hb_last_ms), (long long)(now - c->hb_last_ms),
                    c->hb_last);
        else
            sup_log("%s HUNG (no heartbeat for %lld ms) -> SIGKILL; no heartbeat since it started",
                    c->name, (long long)(now - c->started_ms));
        kill(c->pid, SIGKILL);
        c->hung = true;
    }
}

/* ms until the earliest heartbeat deadline of a running child, or -1 if none. */
static int watchdog_timeout(int64_t now)
{
    int64_t due = INT64_MAX;
    for (size_t i = 0; i < NKIDS; i++)
        if (kids[i].pid > 0 && !kids[i].hung && hb_deadline(&kids[i]) < due)
            due = hb_deadline(&kids[i]);
    if (due == INT64_MAX)
        return -1;
    return due <= now ? 0 : (int)(due - now);
}

/* Restart every child whose backoff delay is over. */
static void start_due(int64_t now)
{
    for (size_t i = 0; i < NKIDS; i++) {
        struct child *c = &kids[i];
        if (!c->restart_at_ms || now < c->restart_at_ms)
            continue;
        c->restart_at_ms = 0;
        c->restarts++;
        if (spawn(c) < 0) {
            /* pipe or fork failed (logged by spawn): same as an exit at once, so back off and
             * try again; the supervisor keeps running. A failed execv needs nothing here: the
             * child exits 127 and is reaped like any other exit. */
            uint32_t delay = backoff_next(&c->bo, 0);
            sup_log("%s: restart #%u could not be started; restart #%u in %u ms", c->name,
                    c->restarts, c->restarts + 1, delay);
            soak_line("kind=restart name=%s pid=0 restart=%u failed=1 next_in_ms=%u", c->name,
                      c->restarts, delay);
            c->restart_at_ms = now + delay;
            continue;
        }
        soak_line("kind=restart name=%s pid=%ld restart=%u", c->name, (long)c->pid, c->restarts);
    }
}

/* How many children have had their first start, in table order (pumpd, hub, sampler). */
static size_t first_started;
static int64_t wait_since_ms; /* when the wait for the next child's socket began */
static bool wait_logged;      /* the "not ready" line for this wait has been written */

/* First start of the next children in table order, each once the socket it waits for is ready.
 * Never blocks: if a socket isn't ready, it returns and the loop checks again within
 * CFG_START_POLL_MS. Returns 0, or -1 if a child could not be started (pipe or fork failed):
 * like any first start, that stops the supervisor (exit 2). */
static int start_in_order(void)
{
    if (stopping) /* a shutdown during the wait starts nothing new */
        return 0;
    while (first_started < NKIDS) {
        struct child *c = &kids[first_started];
        if (c->waits_for) {
            /* /proc/net/unix (sockready.c): a socket file left by an earlier run has no
             * entry, and nothing connects, so pumpd's one connection slot is never taken. */
            if (!sock_ready(c->wait_path, c->need_listen)) {
                /* Too long: say so once, but keep waiting. Starting c anyway would break the
                 * order (the hub can't water without pumpd); exiting would leave nothing
                 * running. The child before it is still supervised and restarted as usual. */
                int64_t waited = now_ms() - wait_since_ms;
                if (!wait_logged && waited >= start_wait_ms) {
                    sup_log("%s not ready after %lld ms: %s not started; still waiting",
                            c->wait_path, (long long)waited, c->name);
                    wait_logged = true;
                }
                return 0;
            }
            sup_log("%s ready after %lld ms; starting %s", c->waits_for,
                    (long long)(now_ms() - wait_since_ms), c->name);
        }
        if (spawn(c) < 0)
            return -1;
        first_started++;
        wait_since_ms = now_ms();
        wait_logged = false;
    }
    return 0;
}

static size_t pending_restarts(void)
{
    size_t n = 0;
    for (size_t i = 0; i < NKIDS; i++)
        n += kids[i].restart_at_ms != 0;
    return n;
}

static void signal_all(int sig)
{
    for (size_t i = 0; i < NKIDS; i++)
        if (kids[i].pid > 0)
            kill(kids[i].pid, sig);
}


/* Ask every child to stop. The main loop SIGKILLs the rest at the deadline. */
static void begin_stop(const char *why)
{
    if (stopping)
        return;
    stopping = true;
    stop_deadline_ms = now_ms() + CFG_STOP_GRACE_MS;
    sup_log("%s: SIGTERM to every child, SIGKILL after %d ms", why, CFG_STOP_GRACE_MS);
    for (size_t i = 0; i < NKIDS; i++) {
        if (kids[i].restart_at_ms) {
            sup_log("%s: pending restart cancelled (stopping)", kids[i].name);
            kids[i].restart_at_ms = 0;
        }
    }
    /* Stopping while a first start still waits for its socket: those children never start. */
    for (size_t i = first_started; i < NKIDS; i++)
        sup_log("%s: never started (stopping)", kids[i].name);
    signal_all(SIGTERM);
}

/* SIGKILL every child still running, wait for each one, and print what it left in its pipe. */
static void kill_rest(void)
{
    for (size_t i = 0; i < NKIDS; i++) {
        if (kids[i].pid > 0) {
            sup_log("%s (pid %ld) still running: SIGKILL", kids[i].name, (long)kids[i].pid);
            kill(kids[i].pid, SIGKILL);
        }
    }
    for (size_t i = 0; i < NKIDS; i++) {
        struct child *c = &kids[i];
        if (c->pid <= 0)
            continue;
        int status;
        pid_t r;
        while ((r = waitpid(c->pid, &status, 0)) < 0 && errno == EINTR)
            ;
        close_pipe(c);
        if (r == c->pid)
            log_exit(c, status, "");
        else
            sup_log("waitpid %s (pid %ld): %s", c->name, (long)c->pid, strerror(errno));
        c->pid = 0;
    }
}

static int usage(void)
{
    fprintf(stderr, "usage: supervisor [-d DIR] [-t] [--web-port N] --sim\n"
                    "  --sim   required: pumpd uses its SIMULATED relay (the only backend so far)\n"
                    "  -d DIR  data dir passed to every child (default ~/plant-data)\n"
                    "  --web-port N  plantweb's port (default %d)\n"
                    "  -t      TESTS ONLY: short restart backoff (%d ms -> %d ms, reset after %d ms),\n"
                    "          heartbeat timeout %d ms (%d ms before the first), soak log status\n"
                    "          every %d ms; never for a real run\n",
            CFG_WEB_PORT, CFG_TEST_BACKOFF_MIN_MS, CFG_TEST_BACKOFF_MAX_MS, CFG_TEST_STABLE_UPTIME_MS,
            CFG_TEST_HEARTBEAT_TIMEOUT_MS, CFG_TEST_HEARTBEAT_STARTUP_MS, CFG_TEST_STATUS_PERIOD_MS);
    return EXIT_USAGE;
}

int main(int argc, char **argv)
{
    bool sim = false;
    snprintf(web_port, sizeof web_port, "%d", CFG_WEB_PORT);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sim") == 0)
            sim = true;
        else if (strcmp(argv[i], "-t") == 0) {
            test_timings = true;
            backoff_min_ms = CFG_TEST_BACKOFF_MIN_MS;
            backoff_max_ms = CFG_TEST_BACKOFF_MAX_MS;
            stable_uptime_ms = CFG_TEST_STABLE_UPTIME_MS;
            start_wait_ms = CFG_TEST_START_WAIT_MS;
            hb_startup_ms = CFG_TEST_HEARTBEAT_STARTUP_MS;
            hb_timeout_ms = CFG_TEST_HEARTBEAT_TIMEOUT_MS;
            status_period_ms = CFG_TEST_STATUS_PERIOD_MS;
        } else if (strcmp(argv[i], "--web-port") == 0 && i + 1 < argc) {
            char *end;
            errno = 0;
            long v = strtol(argv[++i], &end, 10);
            if (errno || end == argv[i] || *end || v < 1 || v > 65535)
                return usage();
            snprintf(web_port, sizeof web_port, "%ld", v);
        } else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            int n = snprintf(dir, sizeof dir, "%s", argv[++i]);
            if (n <= 0 || (size_t)n >= sizeof dir)
                return usage();
        } else
            return usage();
    }
    if (!sim)
        return usage();
    if (!dir[0] && default_data_dir(dir, sizeof dir) < 0) {
        fprintf(stderr, "supervisor: $HOME unset; pass -d DIR\n");
        return EXIT_USAGE;
    }
    if (setup_children() < 0)
        return EXIT_SYSERR;
    if (test_timings)
        sup_log("TEST TIMINGS (-t): restart backoff %u ms -> %u ms, reset after %u ms, "
                "start wait %u ms, heartbeat timeout %u ms (%u ms before the first), soak log "
                "every %u ms; TESTS ONLY",
                backoff_min_ms, backoff_max_ms, stable_uptime_ms, start_wait_ms, hb_timeout_ms,
                hb_startup_ms, status_period_ms);

    /* Block these before the first fork so none is missed; they are read from sfd. */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    if (sigprocmask(SIG_BLOCK, &mask, &orig_mask) < 0) {
        sup_log("sigprocmask: %s", strerror(errno));
        return EXIT_SYSERR;
    }
    int sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (sfd < 0) {
        sup_log("signalfd: %s", strerror(errno));
        return EXIT_SYSERR;
    }

    sup_started_ms = now_ms();
    next_status_ms = sup_started_ms + status_period_ms;
    soak_open();
    /* First line of every run: proves from the soak log itself which code ran and that it used
     * real timings (test_timings=0). dir goes last: it may contain spaces. */
    soak_line("kind=start pid=%ld backend=sim test_timings=%d rev=%s dir=%s", (long)getpid(),
              test_timings ? 1 : 0, GIT_REV, dir);

    int rc = EXIT_OK;
    if (spawn(&kids[0]) < 0) /* pumpd; the others are started in order from the loop */
        return EXIT_SYSERR;
    first_started = 1;
    wait_since_ms = now_ms();

    /* Copy the children's stderr, start the rest in order, reap them as they exit and restart
     * them after their backoff, until none is running, waiting to restart or still to start. */
    while (reap() + pending_restarts() + (stopping ? 0 : NKIDS - first_started) > 0) {
        if (!stopping && start_in_order() < 0) {
            rc = EXIT_SYSERR;
            begin_stop("startup failed");
        }
        if (stopping && stop_deadline_ms - now_ms() <= 0) {
            kill_rest();
            break;
        }
        int timeout = poll_timeout(now_ms(), stopping, stop_deadline_ms);
        if (!stopping) { /* the next heartbeat deadline and status line also end the wait */
            int wd = watchdog_timeout(now_ms());
            if (wd >= 0 && (timeout < 0 || wd < timeout))
                timeout = wd;
            int64_t st = next_status_ms - now_ms();
            int sd = st <= 0 ? 0 : (int)st;
            if (timeout < 0 || sd < timeout)
                timeout = sd;
        }
        /* Waiting for a socket: no event says "now listening", so check again shortly. */
        if (!stopping && first_started < NKIDS && (timeout < 0 || timeout > CFG_START_POLL_MS))
            timeout = CFG_START_POLL_MS;
        struct pollfd pfd[2 * NKIDS + 1];
        struct child *who[2 * NKIDS + 1];
        bool is_hb[2 * NKIDS + 1];
        nfds_t n = 0;
        pfd[n] = (struct pollfd){.fd = sfd, .events = POLLIN};
        is_hb[n] = false;
        who[n++] = NULL;
        for (size_t i = 0; i < NKIDS; i++) {
            if (kids[i].err_fd >= 0) {
                pfd[n] = (struct pollfd){.fd = kids[i].err_fd, .events = POLLIN};
                is_hb[n] = false;
                who[n++] = &kids[i];
            }
            if (kids[i].hb_fd >= 0) {
                pfd[n] = (struct pollfd){.fd = kids[i].hb_fd, .events = POLLIN};
                is_hb[n] = true;
                who[n++] = &kids[i];
            }
        }
        if (poll(pfd, n, timeout) < 0) {
            if (errno == EINTR)
                continue;
            /* Can't watch the children any more: stop them without printing their output. */
            sup_log("poll: %s", strerror(errno));
            begin_stop("poll failed");
            struct timespec grace = {.tv_sec = CFG_STOP_GRACE_MS / 1000,
                                     .tv_nsec = (CFG_STOP_GRACE_MS % 1000) * 1000000L};
            nanosleep(&grace, NULL);
            kill_rest();
            rc = EXIT_SYSERR;
            break;
        }
        for (nfds_t i = 1; i < n; i++) {
            if (!pfd[i].revents)
                continue;
            if (is_hb[i])
                read_heartbeat(who[i]);
            else
                read_child(who[i]);
        }
        if (!stopping) /* nobody is killed as HUNG while stopping: the grace period applies */
            watchdog(now_ms());
        if (!stopping && now_ms() >= next_status_ms) {
            soak_status(now_ms());
            next_status_ms += status_period_ms;
            if (next_status_ms <= now_ms()) /* fell behind (e.g. suspended): no burst of lines */
                next_status_ms = now_ms() + status_period_ms;
        }
        if (!stopping) /* never start anything while stopping */
            start_due(now_ms());
        if (pfd[0].revents) { /* SIGCHLD needs nothing here: reap() at the top of the loop */
            struct signalfd_siginfo si;
            while (read(sfd, &si, sizeof si) == (ssize_t)sizeof si)
                if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT)
                    begin_stop(si.ssi_signo == SIGTERM ? "SIGTERM" : "SIGINT");
        }
    }
    for (size_t i = 0; i < NKIDS; i++)
        close_pipe(&kids[i]);
    sup_log("%s; exit %d", stopping ? "stopped" : "all children have exited", rc);
    if (soak_fd >= 0)
        close(soak_fd);
    close(sfd);
    return rc;
}
