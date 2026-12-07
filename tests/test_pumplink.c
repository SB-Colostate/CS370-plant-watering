/* hub/pumplink.c against a scripted fake pumpd: a real AF_UNIX SOCK_SEQPACKET listener at
 * <tmp>/pumpd.sock, driven by the test. Time is passed in (pumplink never reads a clock), so the
 * ALIVE, retry and HELLO timeouts are checked without sleeping. No hardware, no pumpd process. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "actuator/pump.h"
#include "hub/pumplink.h"
#include "pumpd/pumpmsg.h"
#include "unit.h"

#define MS 1000000ull

static char root[] = "/tmp/plant-test-XXXXXX";
static int case_no;
static char dir[PATH_MAX];
static int lfd = -1; /* fake pumpd's listening socket */
static int pfd = -1; /* its connection to the hub */
static struct pumplink L;
static struct pl_report R;
static uint64_t T;

static void fake_listen(void)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    int n = snprintf(a.sun_path, sizeof a.sun_path, "%.80s/%s", dir, PUMPD_SOCK_FILE);
    CHECK(n > 0 && (size_t)n < sizeof a.sun_path);
    lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0);
    CHECK(lfd >= 0);
    CHECK(bind(lfd, (struct sockaddr *)&a, sizeof a) == 0);
    CHECK(listen(lfd, 4) == 0);
}

static void fake_unlisten(void)
{
    if (pfd >= 0)
        close(pfd);
    if (lfd >= 0)
        close(lfd);
    pfd = lfd = -1;
    char p[PATH_MAX + 16];
    snprintf(p, sizeof p, "%s/%s", dir, PUMPD_SOCK_FILE);
    unlink(p);
}

/* A new case: fresh dir, link initialised at T = 100 s. */
static void setup(bool listening)
{
    snprintf(dir, sizeof dir, "%s/%d", root, ++case_no);
    CHECK(mkdir(dir, 0700) == 0);
    T = 100000 * MS;
    pumplink_init(&L, dir, 4242);
    if (listening)
        fake_listen();
}

static void teardown(void)
{
    uint32_t ran;
    pumplink_close(&L, T, &ran);
    fake_unlisten();
}

/* The next message from the hub, waiting up to 200 ms. 0 if none. */
static int fake_recv(struct pumpmsg *m)
{
    struct pollfd p = {.fd = pfd, .events = POLLIN};
    if (poll(&p, 1, 200) <= 0)
        return 0;
    ssize_t r = recv(pfd, m, sizeof *m, 0);
    return r == (ssize_t)sizeof *m && pumpmsg_check(m, (size_t)r, 1) == NULL;
}

static void fake_send(enum pumpmsg_type type, uint32_t seq, uint32_t value, uint8_t why, uint8_t state)
{
    struct pumpmsg m = pumpmsg_make(type, seq, value);
    m.why = why;
    m.state = state;
    CHECK(send(pfd, &m, sizeof m, MSG_NOSIGNAL) == (ssize_t)sizeof m);
}

static int next(void) { return pumplink_next(&L, T, &R); }

/* Bring the link up: connect + HELLO, accept, WELCOME. */
static void up(void)
{
    CHECK(next() == 0); /* connects and says HELLO; nothing to report yet */
    CHECK(pumplink_fd(&L) >= 0 && !pumplink_up(&L));
    pfd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK);
    CHECK(pfd >= 0);
    struct pumpmsg m;
    CHECK(fake_recv(&m) && m.type == PM_HELLO && m.value == 4242);
    fake_send(PM_WELCOME, 0, 0, 0, PUMP_OFF);
    CHECK(next() == 1 && R.kind == PL_UP && R.state == PUMP_OFF);
    CHECK(pumplink_up(&L));
}

/* ---------------------------------------------------------------- tests */

static void test_no_pumpd_retries_quietly(void)
{
    setup(false);
    CHECK(next() == 0 && pumplink_fd(&L) < 0 && !pumplink_up(&L));
    CHECK(pumplink_due_ms(&L, T) == PUMPLINK_RETRY_MS);
    T += 999 * MS;
    CHECK(next() == 0 && pumplink_due_ms(&L, T) == 1);
    CHECK(pumplink_start(&L, T, 3000) == -1); /* nothing sent while down */
    fake_listen();                            /* pumpd appears */
    T += 1 * MS;
    up();
    teardown();
}

static void test_alive_every_500_ms_and_no_spin(void)
{
    setup(true);
    up();
    struct pumpmsg m;
    CHECK(pumplink_due_ms(&L, T) == PUMPLINK_ALIVE_MS); /* nothing due now: no busy loop */
    T += 499 * MS;
    CHECK(next() == 0 && !fake_recv(&m));
    T += 1 * MS;
    CHECK(next() == 0 && fake_recv(&m) && m.type == PM_ALIVE);
    CHECK(pumplink_due_ms(&L, T) == PUMPLINK_ALIVE_MS);
    CHECK(next() == 0 && !fake_recv(&m)); /* again at once: nothing more sent */
    teardown();
}

static void test_run_matched_by_seq(void)
{
    setup(true);
    up();
    struct pumpmsg m;
    CHECK(pumplink_start(&L, T, 3000) == 0);
    CHECK(fake_recv(&m) && m.type == PM_START && m.value == 3000);
    uint32_t seq = m.seq;
    CHECK(pumplink_start(&L, T, 3000) == -1); /* one run at a time */
    fake_send(PM_STARTED, seq + 7, 0, 0, PUMP_ON); /* not ours: ignored */
    CHECK(next() == 0 && L.ignored == 1);
    fake_send(PM_STARTED, seq, 0, 0, PUMP_ON);
    CHECK(next() == 1 && R.kind == PL_STARTED);
    fake_send(PM_STARTED, seq, 0, 0, PUMP_ON); /* a repeat: ignored */
    CHECK(next() == 0 && L.ignored == 2);
    T += 3000 * MS;
    fake_send(PM_STOPPED, seq, 3012, PUMP_END_DOSE_DONE, PUMP_OFF);
    CHECK(next() == 1 && R.kind == PL_STOPPED && R.ran_ms == 3012 && R.why == PUMP_END_DOSE_DONE && !R.unexpected);
    fake_send(PM_STOPPED, seq, 3012, PUMP_END_DOSE_DONE, PUMP_OFF); /* late duplicate: reported as unexpected */
    CHECK(next() == 1 && R.kind == PL_STOPPED && R.unexpected);
    fake_send(PM_STOPPED, seq, 0, PUMP_END_STOPPED, PUMP_OFF); /* ran 0, no run open: harmless, ignored */
    CHECK(next() == 0);
    /* The next run gets a new seq. */
    CHECK(pumplink_start(&L, T, 3000) == 0);
    CHECK(fake_recv(&m) && m.type == PM_ALIVE); /* sent by next() above: 3 s since the START */
    CHECK(fake_recv(&m) && m.type == PM_START && m.seq == seq + 1);
    teardown();
}

static void test_refused_start_is_a_stop(void)
{
    setup(true);
    up();
    struct pumpmsg m;
    CHECK(pumplink_start(&L, T, 3000) == 0 && fake_recv(&m));
    fake_send(PM_STOPPED, m.seq, 0, PUMP_END_REFUSED, PUMP_FAULT);
    CHECK(next() == 1 && R.kind == PL_STOPPED && R.why == PUMP_END_REFUSED && R.state == PUMP_FAULT);
    CHECK(!L.run_open);
    teardown();
}

static void test_drop_mid_run_reports_the_run(void)
{
    setup(true);
    up();
    struct pumpmsg m;
    CHECK(pumplink_start(&L, T, 3000) == 0 && fake_recv(&m));
    fake_send(PM_STARTED, m.seq, 0, 0, PUMP_ON);
    CHECK(next() == 1 && R.kind == PL_STARTED);
    T += 1500 * MS;
    close(pfd); /* pumpd killed */
    pfd = -1;
    CHECK(next() == 1 && R.kind == PL_DOWN && R.run_open && R.ran_ms == 1500);
    CHECK(!pumplink_up(&L) && pumplink_fd(&L) < 0 && L.drops == 1);
    CHECK(next() == 0);                                       /* nothing more */
    CHECK(pumplink_due_ms(&L, T) == PUMPLINK_RETRY_MS);       /* reconnects after a second */
    T += PUMPLINK_RETRY_MS * MS;
    up(); /* a restarted pumpd */
    teardown();
}

static void test_drop_while_idle(void)
{
    setup(true);
    up();
    close(pfd);
    pfd = -1;
    CHECK(next() == 1 && R.kind == PL_DOWN && !R.run_open);
    teardown();
}

static void test_send_failure_drops_with_the_run(void)
{
    setup(true);
    up();
    close(pfd); /* gone before the START is sent */
    pfd = -1;
    CHECK(pumplink_start(&L, T, 3000) == 0); /* the send fails: the run is reported as lost */
    CHECK(next() == 1 && R.kind == PL_DOWN && R.run_open && R.ran_ms == 0);
    teardown();
}

static void test_reject_and_no_welcome(void)
{
    setup(true);
    CHECK(next() == 0);
    pfd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK);
    struct pumpmsg m;
    CHECK(fake_recv(&m) && m.type == PM_HELLO);
    fake_send(PM_REJECT, 0, PM_REJ_BUSY, 0, 0); /* another hub is connected */
    CHECK(next() == 0 && !pumplink_up(&L) && pumplink_fd(&L) < 0);
    close(pfd);
    pfd = -1;
    CHECK(pumplink_due_ms(&L, T) == PUMPLINK_RETRY_MS);

    T += PUMPLINK_RETRY_MS * MS;
    CHECK(next() == 0 && pumplink_fd(&L) >= 0); /* new attempt; this time pumpd says nothing */
    pfd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK);
    T += (PUMPD_HELLO_MS - 1) * MS;
    CHECK(next() == 0 && pumplink_fd(&L) >= 0);
    T += 1 * MS;
    CHECK(next() == 0 && pumplink_fd(&L) < 0 && !pumplink_up(&L)); /* gave up waiting */
    teardown();
}

static void test_garbage_drops(void)
{
    setup(true);
    up();
    char junk[16] = "not a pumpmsg!!";
    CHECK(send(pfd, junk, sizeof junk, MSG_NOSIGNAL) == (ssize_t)sizeof junk);
    CHECK(next() == 1 && R.kind == PL_DOWN);
    teardown();

    setup(true);
    up();
    fake_send(PM_WELCOME, 0, 0, 0, PUMP_OFF); /* a second WELCOME: protocol error */
    CHECK(next() == 1 && R.kind == PL_DOWN);
    teardown();
}

static void test_close_reports_an_open_run(void)
{
    setup(true);
    up();
    struct pumpmsg m;
    CHECK(pumplink_start(&L, T, 3000) == 0 && fake_recv(&m));
    fake_send(PM_STARTED, m.seq, 0, 0, PUMP_ON);
    CHECK(next() == 1 && R.kind == PL_STARTED);
    T += 700 * MS;
    uint32_t ran = 99;
    CHECK(pumplink_close(&L, T, &ran) && ran == 700);
    CHECK(fake_recv(&m) && m.type == PM_STOP); /* best-effort STOP before closing */
    CHECK(!pumplink_close(&L, T, &ran) && ran == 0);
    fake_unlisten();
}

int main(void)
{
    if (!mkdtemp(root)) {
        perror("mkdtemp");
        return 1;
    }
    RUN(test_no_pumpd_retries_quietly);
    RUN(test_alive_every_500_ms_and_no_spin);
    RUN(test_run_matched_by_seq);
    RUN(test_refused_start_is_a_stop);
    RUN(test_drop_mid_run_reports_the_run);
    RUN(test_drop_while_idle);
    RUN(test_send_failure_drops_with_the_run);
    RUN(test_reject_and_no_welcome);
    RUN(test_garbage_drops);
    RUN(test_close_reports_an_open_run);
    char cmd[PATH_MAX + 16];
    snprintf(cmd, sizeof cmd, "rm -rf %s", root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", root);
    return unit_done("test_pumplink");
}
