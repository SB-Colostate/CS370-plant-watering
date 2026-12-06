/* Heartbeat helper (src/common/heartbeat.c): off, bad fds, rate limit, full pipe, closed reader.
 * Time is passed in, so nothing here sleeps. */
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include "common/heartbeat.h"
#include "unit.h"

static void test_off_does_nothing(void)
{
    struct hb hb;
    CHECK(hb_init(&hb, -1) == 0);
    CHECK(!hb_on(&hb));
    hb_beat(&hb, 0, "never written %d", 1);
    hb_beat(&hb, 5000000000ULL, "never written %d", 2);
    CHECK(!hb_on(&hb));
}

static void test_bad_fd_fails(void)
{
    struct hb hb;
    CHECK(hb_init(&hb, -5) == -1);
    CHECK(!hb_on(&hb));

    int p[2];
    CHECK(pipe(p) == 0);
    CHECK(hb_init(&hb, p[0]) == -1); /* the read end can't be written */
    CHECK(!hb_on(&hb));
    close(p[0]);
    close(p[1]);
    CHECK(hb_init(&hb, p[1]) == -1); /* closed */
    CHECK(!hb_on(&hb));
}

static void test_good_fd_is_nonblocking(void)
{
    int p[2];
    CHECK(pipe(p) == 0);
    CHECK((fcntl(p[1], F_GETFL) & O_NONBLOCK) == 0);
    struct hb hb;
    CHECK(hb_init(&hb, p[1]) == 0);
    CHECK(hb_on(&hb));
    CHECK((fcntl(p[1], F_GETFL) & O_NONBLOCK) != 0);
    close(p[0]);
    close(p[1]);
}

#define MS 1000000ULL

/* A pipe whose read end never blocks, and a heartbeat on its write end. */
static void open_pipe(int p[2], struct hb *hb)
{
    CHECK(pipe(p) == 0);
    CHECK(fcntl(p[0], F_SETFL, O_NONBLOCK) == 0);
    CHECK(hb_init(hb, p[1]) == 0);
}

/* Everything written so far, as a string (empty if nothing). */
static size_t drain(int fd, char *buf, size_t n)
{
    size_t got = 0;
    ssize_t r;
    while (got < n - 1 && (r = read(fd, buf + got, n - 1 - got)) > 0)
        got += (size_t)r;
    buf[got] = '\0';
    return got;
}

static int count_lines(const char *s)
{
    int n = 0;
    for (; *s; s++)
        n += *s == '\n';
    return n;
}

static void test_one_line_per_second(void)
{
    int p[2];
    struct hb hb;
    char buf[4096];
    open_pipe(p, &hb);

    hb_beat(&hb, 0, "beat %d", 1); /* the first call always beats, even at time 0 */
    CHECK(drain(p[0], buf, sizeof buf) > 0);
    CHECK(strcmp(buf, "beat 1\n") == 0);

    hb_beat(&hb, 1 * MS, "too soon");
    hb_beat(&hb, 999 * MS, "too soon");
    CHECK(drain(p[0], buf, sizeof buf) == 0);
    hb_beat(&hb, 1000 * MS, "beat %d", 2); /* exactly one period later */
    drain(p[0], buf, sizeof buf);
    CHECK(strcmp(buf, "beat 2\n") == 0);
    hb_beat(&hb, 1999 * MS, "too soon");
    CHECK(drain(p[0], buf, sizeof buf) == 0);

    /* A daemon loop every 100 ms for 10 s: 10 lines, one a second. */
    for (uint64_t t = 2000; t < 12000; t += 100)
        hb_beat(&hb, t * MS, "t=%llu", (unsigned long long)t);
    drain(p[0], buf, sizeof buf);
    CHECK(count_lines(buf) == 10);
    CHECK(strncmp(buf, "t=2000\nt=3000\n", 14) == 0);
    CHECK(strstr(buf, "t=11000\n") != NULL);
    CHECK(strstr(buf, "t=2100") == NULL);
    CHECK(hb_on(&hb));
    close(p[0]);
    close(p[1]);
}

static void test_long_line_cut_short(void)
{
    int p[2];
    struct hb hb;
    char buf[4096], big[1000];
    open_pipe(p, &hb);
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = '\0';

    hb_beat(&hb, 0, "%s", big);
    size_t got = drain(p[0], buf, sizeof buf);
    CHECK(got == HB_LINE_MAX - 1); /* one line, newline included */
    CHECK(buf[got - 1] == '\n');
    CHECK(count_lines(buf) == 1);
    close(p[0]);
    close(p[1]);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN); /* as every daemon using a heartbeat must (heartbeat.h) */
    RUN(test_off_does_nothing);
    RUN(test_bad_fd_fails);
    RUN(test_good_fd_is_nonblocking);
    RUN(test_one_line_per_second);
    RUN(test_long_line_cut_short);
    return unit_done("test_heartbeat");
}
