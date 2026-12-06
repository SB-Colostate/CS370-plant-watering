#include "supervisor/procstat.h"

#include <inttypes.h>
#include <string.h>

long proc_rss_kb_in(FILE *f)
{
    char line[256];
    long kb;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "VmRSS: %ld kB", &kb) == 1)
            return kb;
    return -1;
}

int64_t proc_cpu_ticks_in(FILE *f)
{
    char buf[1024];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = '\0';
    char *p = strrchr(buf, ')');
    if (!p)
        return -1;
    /* after ')': state(3) ppid pgrp session tty_nr tpgid flags minflt cminflt majflt cmajflt
     * utime(14) stime(15) */
    int64_t ut, st;
    if (sscanf(p + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %" SCNd64 " %" SCNd64, &ut,
               &st) != 2)
        return -1;
    return ut + st;
}

static FILE *open_proc(pid_t pid, const char *what)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/%s", (long)pid, what);
    return fopen(path, "re");
}

long proc_read_rss_kb(pid_t pid)
{
    FILE *f = open_proc(pid, "status");
    if (!f)
        return -1;
    long kb = proc_rss_kb_in(f);
    fclose(f);
    return kb;
}

int64_t proc_read_cpu_ticks(pid_t pid)
{
    FILE *f = open_proc(pid, "stat");
    if (!f)
        return -1;
    int64_t t = proc_cpu_ticks_in(f);
    fclose(f);
    return t;
}
