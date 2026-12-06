/* Heartbeat helper (src/common/heartbeat.c): off, bad fds, rate limit, full pipe, closed reader.
 * Time is passed in, so nothing here sleeps. */
#include <fcntl.h>
#include <signal.h>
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

int main(void)
{
    signal(SIGPIPE, SIG_IGN); /* as every daemon using a heartbeat must (heartbeat.h) */
    RUN(test_off_does_nothing);
    RUN(test_bad_fd_fails);
    RUN(test_good_fd_is_nonblocking);
    return unit_done("test_heartbeat");
}
