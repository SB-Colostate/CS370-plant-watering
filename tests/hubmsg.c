/* Test helper: send one hand-made datagram to a hub socket (valid or deliberately malformed).
 *   hubmsg SOCKPATH [FIELD=VALUE ...]
 * Starts from a valid MSG_ACK of lockout 1 (PUMP_NO_FLOW) and overrides the given fields:
 *   magic version type pid seq sensor flags pad0 pad1 value   (struct plant_msg, common/msg.h)
 *   len=N   send N bytes (0..64) instead of 32; bytes past the struct are 0
 * A sample: type=1 sensor=1 value=500 pid=4242 seq=0. Exit 0 if sent, 1 if not (errno printed). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "common/msg.h"
#include "store/record.h"

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: hubmsg SOCKPATH [FIELD=VALUE ...]\n");
        return 2;
    }
    struct plant_msg m = {.magic = MSG_MAGIC, .version = MSG_VERSION, .type = MSG_ACK,
                          .sampler_pid = (uint32_t)getpid(), .sensor_id = SENSOR_SYSTEM, .value = 1};
    long len = (long)sizeof m;
    for (int i = 2; i < argc; i++) {
        const char *eq = strchr(argv[i], '=');
        char *end;
        long long v = eq ? strtoll(eq + 1, &end, 0) : 0;
        if (!eq || end == eq + 1 || *end) {
            fprintf(stderr, "hubmsg: bad argument '%s'\n", argv[i]);
            return 2;
        }
        size_t k = (size_t)(eq - argv[i]);
#define FIELD(name, lval) else if (k == strlen(name) && strncmp(argv[i], name, k) == 0) lval = v
        if (0) {
        }
        FIELD("magic", m.magic);
        FIELD("version", m.version);
        FIELD("type", m.type);
        FIELD("pid", m.sampler_pid);
        FIELD("seq", m.sampler_seq);
        FIELD("sensor", m.sensor_id);
        FIELD("flags", m.flags);
        FIELD("pad0", m.pad0);
        FIELD("pad1", m.pad1);
        FIELD("value", m.value);
        FIELD("len", len);
        else {
            fprintf(stderr, "hubmsg: unknown field in '%s'\n", argv[i]);
            return 2;
        }
#undef FIELD
    }
    if (len < 0 || len > 64) {
        fprintf(stderr, "hubmsg: len must be 0..64\n");
        return 2;
    }
    unsigned char buf[64] = {0};
    memcpy(buf, &m, sizeof m);

    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (snprintf(a.sun_path, sizeof a.sun_path, "%s", argv[1]) >= (int)sizeof a.sun_path) {
        fprintf(stderr, "hubmsg: socket path too long\n");
        return 2;
    }
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0 || sendto(fd, buf, (size_t)len, 0, (struct sockaddr *)&a, sizeof a) != len) {
        fprintf(stderr, "hubmsg: send to %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    close(fd);
    return 0;
}
