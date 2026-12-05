/* Test helper: a stand-in hub for `plantctl ack`, to test what plantctl accepts as confirmation.
 *   fakehub DIR HOLD_S [KIND:VALUE ...]
 * Opens the store (holding LOCK, as a hub does), binds DIR/hub.sock, creates DIR/fakehub.ready,
 * waits (at most 30 s) for one datagram, then appends the given records (KIND = REC_EV_* number)
 * with STORE_DURABLE, keeps LOCK for HOLD_S more seconds and exits. It never runs the engine. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "common/config.h"
#include "store/store.h"

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: fakehub DIR HOLD_S [KIND:VALUE ...]\n");
        return 2;
    }
    const char *dir = argv[1];
    int hold = atoi(argv[2]);

    struct store s = {0};
    struct store_recovery rec;
    int rc = store_open(&s, dir, &rec);
    if (rc != 0)
        return rc;

    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (snprintf(a.sun_path, sizeof a.sun_path, "%s/%s", dir, CFG_SOCK_FILE) >= (int)sizeof a.sun_path)
        return 2;
    unlink(a.sun_path);
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        fprintf(stderr, "fakehub: bind %s: %s\n", a.sun_path, strerror(errno));
        return 2;
    }
    char ready[PATH_MAX];
    snprintf(ready, sizeof ready, "%s/fakehub.ready", dir);
    close(open(ready, O_CREAT | O_WRONLY, 0600));

    struct pollfd p = {.fd = fd, .events = POLLIN};
    if (poll(&p, 1, 30000) != 1) {
        fprintf(stderr, "fakehub: no datagram\n");
        return 2;
    }
    char buf[64];
    (void)recv(fd, buf, sizeof buf, 0);

    for (int i = 3; i < argc && rc == 0; i++) {
        char *end;
        long kind = strtol(argv[i], &end, 10);
        if (*end != ':' || kind < 1 || kind > 15)
            return 2;
        struct record r = {.sensor_id = SENSOR_SYSTEM, .flags = REC_EVENT_FLAGS((unsigned)kind),
                           .mono_ns = 1, .wall_s = 1, .value = (int32_t)strtol(end + 1, NULL, 0)};
        rc = store_append(&s, &r, STORE_DURABLE);
    }
    sleep((unsigned)hold);
    close(fd);
    unlink(a.sun_path);
    int crc = store_close(&s);
    return rc ? rc : crc;
}
