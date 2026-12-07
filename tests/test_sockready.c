/* Socket readiness from /proc/net/unix text (src/supervisor/sockready.c), fed from strings. */
#include <stdio.h>
#include <string.h>

#include "supervisor/sockready.h"
#include "unit.h"

/* Real lines from the container, with a pumpd and a hub running in "/tmp/x y". */
static const char *proc =
    "Num       RefCount Protocol Flags    Type St Inode Path\n"
    "0000000000000000: 00000002 00000000 00010000 0005 01 166713 /tmp/x y/pumpd.sock\n"
    "0000000000000000: 00000002 00000000 00000000 0002 01 166714 /tmp/x y/hub.sock\n";

static bool ready(const char *text, const char *path, bool need_listen)
{
    FILE *f = fmemopen((void *)text, strlen(text), "r");
    if (!f)
        return false;
    bool r = sock_ready_in(f, path, need_listen);
    fclose(f);
    return r;
}

static void test_exact_path_with_spaces(void)
{
    CHECK(ready(proc, "/tmp/x y/pumpd.sock", true));
    CHECK(ready(proc, "/tmp/x y/hub.sock", false));
}

static void test_other_paths_dont_match(void)
{
    CHECK(!ready(proc, "/tmp/x/pumpd.sock", true));       /* different dir */
    CHECK(!ready(proc, "/tmp/x y/pumpd.so", true));       /* a prefix of a listed path */
    CHECK(!ready(proc, "/tmp/x y/pumpd.sock2", true));    /* longer than a listed path */
    CHECK(!ready(proc, "tmp/x y/pumpd.sock", true));      /* relative vs absolute */
    CHECK(!ready(proc, "/tmp/x y//pumpd.sock", true));    /* the bound string, not a normalized one */
    CHECK(!ready(proc, "Path", false));                   /* the header is not an entry */
}

/* A stale socket file: nothing bound to it, so no line. */
static void test_stale_file_not_listed(void)
{
    const char *none = "Num       RefCount Protocol Flags    Type St Inode Path\n";
    CHECK(!ready(none, "/tmp/x y/pumpd.sock", true));
    CHECK(!ready(none, "/tmp/x y/hub.sock", false));
    CHECK(!ready("", "/tmp/x y/hub.sock", false));
}

/* Bound but not listening yet (between bind and listen), and an accepted connection, which
 * carries the listener's path: neither is "listening". */
static void test_listen_required(void)
{
    const char *bound_only =
        "0000000000000000: 00000002 00000000 00000000 0005 01 1 /d/pumpd.sock\n";
    const char *accepted =
        "0000000000000000: 00000003 00000000 00000000 0005 03 2 /d/pumpd.sock\n";
    CHECK(!ready(bound_only, "/d/pumpd.sock", true));
    CHECK(ready(bound_only, "/d/pumpd.sock", false));
    CHECK(!ready(accepted, "/d/pumpd.sock", true));
    /* the listener listed after an accepted connection is still found */
    const char *both =
        "0000000000000000: 00000003 00000000 00000000 0005 03 2 /d/pumpd.sock\n"
        "0000000000000000: 00000002 00000000 00010000 0005 01 1 /d/pumpd.sock\n";
    CHECK(ready(both, "/d/pumpd.sock", true));
}

/* An unbound socket has no path; it must not match anything. */
static void test_unbound_line(void)
{
    const char *unbound = "0000000000000000: 00000002 00000000 00000000 0002 01 3\n";
    CHECK(!ready(unbound, "/d/hub.sock", false));
}

int main(void)
{
    RUN(test_exact_path_with_spaces);
    RUN(test_other_paths_dont_match);
    RUN(test_stale_file_not_listed);
    RUN(test_listen_required);
    RUN(test_unbound_line);
    return unit_done("test_sockready");
}
