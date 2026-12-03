/* pumpd (owner: Sam): pump control (actuator/pump.c, unchanged) in its own process, so that the
 * pump is switched OFF when the hub dies, hangs or misbehaves, without the hub's help.
 *
 *   pumpd --sim [-d DIR] [--heartbeat-fd N]
 *
 * Startup: take DIR/pumpd.lock (a second pumpd exits without touching the relay), switch the
 * relay OFF (pump_init), then listen on DIR/pumpd.sock (mode 0600). SIMULATED relay only (--sim:
 * DIR/pump.sim); a GPIO backend is a separate piece of work.
 *
 * The one hub: a connection is accepted only from the same user (SO_PEERCRED), only while no
 * other connection exists (else REJECT BUSY), and is trusted only after a valid HELLO within
 * PUMPD_HELLO_MS. Its START/STOP/ALIVE go to pump.c; reports go back as STARTED/STOPPED.
 *
 * Fail safe: anything wrong with the hub's connection drops it, and dropping it stops the pump:
 * the hub closing it or dying, a receive or send error (including a full send buffer: the hub is
 * not reading), an invalid message, a second HELLO. A new hub always starts with the pump OFF.
 * Independently of all that, pump.c's own rules run every PUMPD_TICK_MS: the dose, the 10-minute
 * cap, and OFF after CFG_PUMP_HUB_TIMEOUT_MS without a message from the hub (a hung hub).
 *
 * Exit: SIGTERM/SIGINT -> relay OFF -> 0. 1 = usage or another pumpd holds the lock; 2 = system
 * call failure; 3 = the relay could not be confirmed OFF on the way out. If pumpd is killed the
 * relay keeps its last state until the next pumpd starts (simulated relay: the file; real relay:
 * must be wired to go OFF when its GPIO is not driven). */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "actuator/pump.h"
#include "actuator/pump_simfile.h"
#include "common/exitcodes.h"
#include "common/paths.h"
#include "pumpd/pumpmsg.h"

#define MS 1000000ull

static volatile sig_atomic_t stop_signal;
static void on_signal(int sig) { stop_signal = sig; }

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static struct pump pc;
static struct {
    int fd;             /* -1: no hub */
    bool hello;         /* HELLO received: this is THE hub */
    pid_t pid;          /* from SO_PEERCRED */
    uint64_t since_ns;  /* connected */
} hub = {.fd = -1};
static uint32_t run_seq; /* seq of the START that began the current run */
static unsigned long runs, rejected, protocol_errors, drops, drops_while_on;

static void reject_and_close(int fd, enum pumpmsg_reject why, pid_t pid, const char *detail);

/* Drop the connection. Before HELLO it was never trusted, so the pump is not its to touch: it just
 * gets REJECT NO_HELLO. After HELLO the pump stops first: no run outlives its hub's connection. */
static void drop_hub(uint64_t now, const char *why)
{
    if (hub.fd < 0)
        return;
    int fd = hub.fd;
    hub.fd = -1;
    if (!hub.hello) {
        reject_and_close(fd, PM_REJ_NO_HELLO, hub.pid, why);
        return;
    }
    hub.hello = false;
    struct pump_report rep;
    pump_stop(&pc, now, &rep);
    drops++;
    if (rep.kind == PUMP_REP_STOPPED) {
        drops_while_on++;
        fprintf(stderr, "pumpd: hub pid %ld dropped: %s; relay %s (run stopped after %u ms)\n", (long)hub.pid, why,
                pump_relay_maybe_on(&pc) ? "OFF FAILED" : "OFF", rep.ran_ms);
    } else {
        fprintf(stderr, "pumpd: hub pid %ld dropped: %s\n", (long)hub.pid, why);
    }
    close(fd);
}

/* Every message to the hub. A failed send (any reason) means the hub can't be relied on. */
static void send_hub(uint64_t now, struct pumpmsg m)
{
    if (hub.fd < 0)
        return;
    ssize_t w;
    do
        w = send(hub.fd, &m, sizeof m, MSG_NOSIGNAL | MSG_DONTWAIT);
    while (w < 0 && errno == EINTR);
    if (w != (ssize_t)sizeof m) {
        char why[96];
        snprintf(why, sizeof why, "send %s failed: %s", pumpmsg_type_name(m.type),
                 w < 0 ? strerror(errno) : "short write");
        drop_hub(now, why);
    }
}

static void reject_and_close(int fd, enum pumpmsg_reject why, pid_t pid, const char *detail)
{
    struct pumpmsg m = pumpmsg_make(PM_REJECT, 0, why);
    (void)send(fd, &m, sizeof m, MSG_NOSIGNAL | MSG_DONTWAIT); /* best effort: it is going away */
    close(fd);
    rejected++;
    fprintf(stderr, "pumpd: rejected a connection from pid %ld: %s%s%s\n", (long)pid, pumpmsg_reject_name(why),
            detail ? ": " : "", detail ? detail : "");
}

/* Pass a pump report on. Reports from the hub's own START carry its seq; the rest the run's. */
static void report(uint64_t now, const struct pump_report *rep, uint32_t seq)
{
    if (rep->kind == PUMP_REP_STARTED) {
        runs++;
        run_seq = seq;
        struct pumpmsg m = pumpmsg_make(PM_STARTED, seq, 0);
        m.state = (uint8_t)pump_state(&pc);
        send_hub(now, m);
    } else if (rep->kind == PUMP_REP_STOPPED) {
        fprintf(stderr, "pumpd: run ended (%s) after %u ms, state %d\n", pump_end_name(rep->why), rep->ran_ms,
                (int)pump_state(&pc));
        struct pumpmsg m = pumpmsg_make(PM_STOPPED, seq, rep->ran_ms);
        m.why = (uint8_t)rep->why;
        m.state = (uint8_t)pump_state(&pc);
        send_hub(now, m);
    }
}

static int listen_fd = -1;

static void accept_all(uint64_t now)
{
    for (;;) {
        int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                fprintf(stderr, "pumpd: accept: %s\n", strerror(errno));
            return;
        }
        struct ucred cr;
        socklen_t crlen = sizeof cr;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) < 0) {
            fprintf(stderr, "pumpd: SO_PEERCRED: %s\n", strerror(errno));
            close(fd);
            continue;
        }
        if (hub.fd >= 0)
            reject_and_close(fd, PM_REJ_BUSY, cr.pid, NULL); /* never touches the current hub or pump */
        else if (cr.uid != geteuid())
            reject_and_close(fd, PM_REJ_NOT_OWNER, cr.pid, NULL);
        else {
            hub.fd = fd;
            hub.hello = false;
            hub.pid = cr.pid;
            hub.since_ns = now;
        }
    }
}

/* A message that passed pumpmsg_check(). The ONLY place that calls pump_start/_stop/_hub_alive,
 * which are what reset pump.c's hub-silence timer: so only valid messages from the hub that said
 * HELLO can keep a run going. Connection attempts, rejected clients and bad packets never get here. */
static void handle(uint64_t now, const struct pumpmsg *m)
{
    struct pump_report rep;
    if (!hub.hello) {
        if (m->type != PM_HELLO) {
            protocol_errors++;
            drop_hub(now, "message before HELLO");
            return;
        }
        hub.hello = true;
        fprintf(stderr, "pumpd: hub pid %ld connected (HELLO pid %u), pump %s\n", (long)hub.pid, m->value,
                pumpmsg_state_name(pump_state(&pc)));
        struct pumpmsg w = pumpmsg_make(PM_WELCOME, 0, 0);
        w.state = (uint8_t)pump_state(&pc);
        send_hub(now, w);
        return;
    }
    switch (m->type) {
    case PM_START: {
        /* A report about the run already going belongs to it; otherwise it answers this START. */
        bool was_on = pump_state(&pc) == PUMP_ON;
        pump_start(&pc, now, m->value, &rep);
        report(now, &rep, was_on ? run_seq : m->seq);
        break;
    }
    case PM_STOP:
        pump_stop(&pc, now, &rep);
        report(now, &rep, run_seq);
        break;
    case PM_ALIVE:
        pump_hub_alive(&pc, now, &rep);
        report(now, &rep, run_seq);
        break;
    default: /* a second HELLO */
        protocol_errors++;
        drop_hub(now, "protocol error: HELLO again");
        break;
    }
}

static void read_hub(uint64_t now)
{
    while (hub.fd >= 0) {
        struct pumpmsg m;
        ssize_t r;
        do
            r = recv(hub.fd, &m, sizeof m, MSG_DONTWAIT | MSG_TRUNC);
        while (r < 0 && errno == EINTR);
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (r <= 0) {
            drop_hub(now, r == 0 ? "connection closed" : strerror(errno));
            return;
        }
        const char *bad = pumpmsg_check(&m, (size_t)r, 1);
        if (bad) {
            char why[96];
            snprintf(why, sizeof why, "protocol error: %s", bad);
            protocol_errors++;
            drop_hub(now, why);
            return;
        }
        handle(now, &m);
    }
}

static int heartbeat_fd = -1;
static uint64_t last_beat_ns;

/* One line a second on the fd the supervisor gave us (proposal; see the PR). Never blocks. */
static void heartbeat(uint64_t now)
{
    if (heartbeat_fd < 0 || now - last_beat_ns < 1000 * MS)
        return;
    last_beat_ns = now;
    char line[160];
    int n = snprintf(line, sizeof line, "pumpd pid=%ld state=%s hub=%s runs=%lu rejected=%lu protocol_errors=%lu drops=%lu drops_while_on=%lu\n",
                     (long)getpid(), pumpmsg_state_name(pump_state(&pc)),
                     hub.fd >= 0 && hub.hello ? "up" : "down", runs, rejected, protocol_errors, drops, drops_while_on);
    if (write(heartbeat_fd, line, (size_t)n) < 0 && errno != EAGAIN && errno != EINTR) {
        fprintf(stderr, "pumpd: heartbeat fd %d: %s; no more heartbeats\n", heartbeat_fd, strerror(errno));
        heartbeat_fd = -1;
    }
}

/* The relay backend. The ONLY code that knows which backend is used: a GPIO backend (Jim) is a
 * new flag and a new branch here, implementing struct pump_backend (actuator/pump.h). Nothing in
 * pump.c, the protocol or the rest of pumpd changes. */
static struct pump_simfile sim_relay;
static int open_relay(const char *dir, struct pump_backend *b, char *desc, size_t n)
{
    if (pump_simfile_open(&sim_relay, dir) < 0)
        return -1;
    *b = pump_simfile_backend(&sim_relay);
    snprintf(desc, n, "SIMULATED relay %s", sim_relay.state_path);
    return 0;
}

static int usage(void)
{
    fprintf(stderr, "usage: pumpd --sim [-d DIR] [--heartbeat-fd N]\n"
                    "  --sim             SIMULATED relay in DIR/pump.sim (the only backend so far)\n"
                    "  -d DIR            data dir (default ~/plant-data)\n"
                    "  --heartbeat-fd N  write one status line a second to fd N\n");
    return EXIT_USAGE;
}

int main(int argc, char **argv)
{
    char dir[PATH_MAX] = "";
    bool sim = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sim") == 0)
            sim = true;
        else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc)
            snprintf(dir, sizeof dir, "%s", argv[++i]);
        else if (strcmp(argv[i], "--heartbeat-fd") == 0 && i + 1 < argc)
            heartbeat_fd = atoi(argv[++i]);
        else
            return usage();
    }
    if (!sim) {
        fprintf(stderr, "pumpd: no relay backend given (only --sim exists so far)\n");
        return usage();
    }
    if (heartbeat_fd != -1 && (heartbeat_fd < 3 || fcntl(heartbeat_fd, F_GETFD) < 0)) {
        fprintf(stderr, "pumpd: --heartbeat-fd must be an open fd >= 3\n");
        return usage();
    }
    if (!dir[0] && default_data_dir(dir, sizeof dir) < 0) {
        fprintf(stderr, "pumpd: no -d and $HOME unusable\n");
        return EXIT_USAGE;
    }

    struct sigaction sa = {.sa_handler = on_signal};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    /* 1. The lock, before touching the relay: a second pumpd must not switch a running dose off. */
    if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
        fprintf(stderr, "pumpd: mkdir %s: %s\n", dir, strerror(errno));
        return EXIT_SYSERR;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", dir, PUMPD_LOCK_FILE) >= (int)sizeof path)
        return EXIT_USAGE;
    int lock_fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_fd < 0) {
        fprintf(stderr, "pumpd: %s: %s\n", path, strerror(errno));
        return EXIT_SYSERR;
    }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) < 0) {
        fprintf(stderr, "pumpd: %s: %s\n", path,
                errno == EWOULDBLOCK ? "another pumpd is running; relay not touched" : strerror(errno));
        return errno == EWOULDBLOCK ? EXIT_USAGE : EXIT_SYSERR;
    }

    /* 2. Relay OFF, before anyone can talk to us. */
    struct pump_backend b;
    char relay_desc[PATH_MAX + 32];
    if (open_relay(dir, &b, relay_desc, sizeof relay_desc) < 0) {
        fprintf(stderr, "pumpd: relay backend under %s unusable\n", dir);
        return EXIT_SYSERR;
    }
    struct pump_params pp;
    pump_params_default(&pp);
    if (pump_init(&pc, &pp, &b, mono_ns()) != 0)
        fprintf(stderr, "pumpd: relay OFF NOT confirmed: FAULT (retrying OFF, refusing every START)\n");

    /* 3. The socket. We hold the lock, so a socket file left behind is from a dead pumpd. */
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (snprintf(a.sun_path, sizeof a.sun_path, "%s/%s", dir, PUMPD_SOCK_FILE) >= (int)sizeof a.sun_path) {
        fprintf(stderr, "pumpd: socket path too long\n");
        return EXIT_USAGE;
    }
    unlink(a.sun_path);
    listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    mode_t old = umask(077);
    int bound = listen_fd >= 0 ? bind(listen_fd, (struct sockaddr *)&a, sizeof a) : -1;
    umask(old);
    if (bound < 0 || listen(listen_fd, 4) < 0) {
        fprintf(stderr, "pumpd: %s: %s\n", a.sun_path, strerror(errno));
        return EXIT_SYSERR;
    }
    fprintf(stderr, "pumpd: pid %ld, %s (%s), listening on %s\n", (long)getpid(), relay_desc,
            pump_state(&pc) == PUMP_FAULT ? "OFF NOT CONFIRMED" : "OFF", a.sun_path);

    int rc = EXIT_OK;
    while (!stop_signal) {
        int polled = hub.fd;
        struct pollfd p[2] = {{.fd = listen_fd, .events = POLLIN}, {.fd = polled, .events = POLLIN}};
        int pr = poll(p, polled >= 0 ? 2 : 1, PUMPD_TICK_MS);
        if (pr < 0 && errno != EINTR) {
            fprintf(stderr, "pumpd: poll: %s\n", strerror(errno));
            rc = EXIT_SYSERR;
            break;
        }
        uint64_t now = mono_ns();
        if (pr > 0 && polled >= 0 && hub.fd == polled && p[1].revents)
            read_hub(now);
        if (pr > 0 && p[0].revents)
            accept_all(now);
        if (hub.fd >= 0 && !hub.hello && now - hub.since_ns >= (uint64_t)PUMPD_HELLO_MS * MS)
            drop_hub(now, "no HELLO in time");
        struct pump_report rep;
        pump_tick(&pc, now, &rep);
        report(now, &rep, run_seq);
        heartbeat(now);
    }

    uint64_t now = mono_ns();
    struct pump_report rep;
    pump_shutdown(&pc, now, &rep);
    report(now, &rep, run_seq);
    if (hub.fd >= 0)
        close(hub.fd);
    close(listen_fd);
    unlink(a.sun_path);
    bool off = !pump_relay_maybe_on(&pc);
    fprintf(stderr, "pumpd: exit (%s), relay %s; runs=%lu rejected=%lu protocol_errors=%lu drops=%lu\n",
            stop_signal ? "signal" : "error", off ? "OFF" : "NOT CONFIRMED OFF", runs, rejected, protocol_errors, drops);
    if (!off)
        return EXIT_DEVICE;
    return rc;
}
