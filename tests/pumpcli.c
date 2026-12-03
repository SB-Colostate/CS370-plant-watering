/* Test helper: a scriptable pumpd client that behaves like the hub (HELLO, then ALIVE every
 * 200 ms) unless told to misbehave. Commands on stdin, one per line:
 *   start MS | stop | alive | hello | garbage | short | quit
 * Every message from pumpd is printed as one line, e.g. "STOPPED seq=1 ran=1500 why=DOSE_DONE state=OFF".
 * usage: pumpcli [-n] [-q] DIR    -n: never say HELLO; -q: no automatic ALIVE */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "actuator/pump.h"
#include "pumpd/client.h"

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

int main(int argc, char **argv)
{
    int no_hello = 0, no_alive = 0;
    const char *dir = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0)
            no_hello = 1;
        else if (strcmp(argv[i], "-q") == 0)
            no_alive = 1;
        else
            dir = argv[i];
    }
    if (!dir) {
        fprintf(stderr, "usage: pumpcli [-n] [-q] DIR\n");
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct pumpd_client c;
    char err[160];
    int rc = no_hello ? pumpd_connect_raw(&c, dir, err, sizeof err)
                      : pumpd_connect(&c, dir, (uint32_t)getpid(), 2000, err, sizeof err);
    if (rc < 0) {
        printf("ERROR %s\n", err);
        return 2;
    }
    printf(no_hello ? "CONNECTED raw\n" : "CONNECTED state=%s\n", pumpmsg_state_name(c.state));
    uint32_t seq = 0;
    uint64_t last_alive = mono_ms();
    char line[64];
    for (;;) {
        struct pollfd p[2] = {{.fd = 0, .events = POLLIN}, {.fd = c.fd, .events = POLLIN}};
        if (poll(p, 2, 50) < 0 && errno != EINTR)
            return 2;
        if (p[1].revents) {
            struct pumpmsg m;
            int r;
            while ((r = pumpd_recv(&c, &m)) == 1)
                printf("%s seq=%u value=%u why=%s state=%s\n", pumpmsg_type_name(m.type), m.seq, m.value,
                       pump_end_name((enum pump_end)m.why), pumpmsg_state_name(m.state));
            if (r < 0) {
                printf("CLOSED\n");
                return 0;
            }
        }
        if (p[0].revents) {
            if (!fgets(line, sizeof line, stdin))
                return 0; /* script done: close the connection */
            int ok = 0;
            if (strncmp(line, "start ", 6) == 0)
                ok = pumpd_send(&c, PM_START, ++seq, (uint32_t)atol(line + 6));
            else if (strcmp(line, "stop\n") == 0)
                ok = pumpd_send(&c, PM_STOP, ++seq, 0);
            else if (strcmp(line, "alive\n") == 0)
                ok = pumpd_send(&c, PM_ALIVE, 0, 0);
            else if (strcmp(line, "hello\n") == 0)
                ok = pumpd_send(&c, PM_HELLO, 0, (uint32_t)getpid());
            else if (strcmp(line, "garbage\n") == 0) {
                struct pumpmsg m = pumpmsg_make(PM_ALIVE, 0, 0);
                m.magic = 0xBAD;
                ok = send(c.fd, &m, sizeof m, MSG_NOSIGNAL) == (ssize_t)sizeof m ? 0 : -1;
            } else if (strcmp(line, "short\n") == 0)
                ok = send(c.fd, "PD", 2, MSG_NOSIGNAL) == 2 ? 0 : -1;
            else if (strcmp(line, "quit\n") == 0)
                return 0;
            if (ok < 0)
                printf("SEND_FAILED %s", line);
        }
        if (!no_alive && !no_hello && mono_ms() - last_alive >= 200) {
            last_alive = mono_ms();
            if (pumpd_send(&c, PM_ALIVE, 0, 0) < 0)
                printf("SEND_FAILED alive\n");
        }
    }
}
