/* supervisor (owner: Jim): mechanism E.
 *
 *   supervisor [-d DIR] --sim
 *
 * --sim is required: it is passed to pumpd, whose SIMULATED relay is the only backend so far.
 * DIR defaults to ~/plant-data and is passed to every child as -d DIR.
 */
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "common/exitcodes.h"
#include "common/paths.h"

static char dir[PATH_MAX];

#define ARGS_MAX 4 /* arguments after argv[0], at most */

/* The children, started in this order: pumpd first, so the relay is OFF before the hub runs
 * (docs/pumpd.md, "Start order"). "DIR" in args stands for the data dir. */
struct child {
    const char *name;               /* binary name, next to the supervisor's own */
    const char *args[ARGS_MAX + 1]; /* NULL-terminated */
    char path[PATH_MAX];
    char *argv[ARGS_MAX + 2];
    pid_t pid; /* 0: not running */
};

static struct child kids[] = {
    {.name = "pumpd", .args = {"--sim", "-d", "DIR"}},
    {.name = "hub", .args = {"-d", "DIR"}},
    {.name = "sampler", .args = {"-d", "DIR"}},
};
#define NKIDS (sizeof kids / sizeof kids[0])

/* Fill in each child's path and argv. The binaries are found next to the supervisor's own
 * (/proc/self/exe), so build/bin/supervisor runs build/bin/pumpd. Returns 0 or -1. */
static int setup_children(void)
{
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n < 0) {
        fprintf(stderr, "supervisor: readlink /proc/self/exe: %s\n", strerror(errno));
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
            fprintf(stderr, "supervisor: path to %s too long\n", c->name);
            return -1;
        }
        size_t a = 0;
        c->argv[a++] = c->path;
        for (size_t j = 0; c->args[j]; j++)
            c->argv[a++] = strcmp(c->args[j], "DIR") == 0 ? dir : (char *)c->args[j];
        c->argv[a] = NULL;
    }
    return 0;
}

/* Exit code of a child whose execv failed (shell convention). */
#define EXIT_EXEC_FAILED 127

/* fork + execv one child. Returns 0, or -1 if fork failed (logged). */
static int spawn(struct child *c)
{
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "supervisor: fork for %s: %s\n", c->name, strerror(errno));
        return -1;
    }
    if (pid == 0) {
        execv(c->path, c->argv);
        fprintf(stderr, "%s: exec %s: %s\n", c->name, c->path, strerror(errno));
        _exit(EXIT_EXEC_FAILED);
    }
    c->pid = pid;
    fprintf(stderr, "supervisor: started %s pid %ld\n", c->name, (long)pid);
    return 0;
}

static void signal_all(int sig)
{
    for (size_t i = 0; i < NKIDS; i++)
        if (kids[i].pid > 0)
            kill(kids[i].pid, sig);
}

static int usage(void)
{
    fprintf(stderr, "usage: supervisor [-d DIR] --sim\n"
                    "  --sim   required: pumpd uses its SIMULATED relay (the only backend so far)\n"
                    "  -d DIR  data dir passed to every child (default ~/plant-data)\n");
    return EXIT_USAGE;
}

int main(int argc, char **argv)
{
    bool sim = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sim") == 0)
            sim = true;
        else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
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
    for (size_t i = 0; i < NKIDS; i++) {
        if (spawn(&kids[i]) < 0) {
            signal_all(SIGTERM);
            return EXIT_SYSERR;
        }
    }
    /* Wait until every child has exited. */
    for (;;)
        if (wait(NULL) < 0 && errno != EINTR)
            break;
    return EXIT_OK;
}
