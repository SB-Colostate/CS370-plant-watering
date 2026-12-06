/* /proc parsing for the soak log (src/supervisor/procstat.c), fed from fixture text (made-up
 * values in the kernel's layout), plus a read of this process's own /proc files. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "supervisor/procstat.h"
#include "unit.h"

static FILE *text(const char *s) { return fmemopen((void *)s, strlen(s), "r"); }

static long rss(const char *s)
{
    FILE *f = text(s);
    long v = f ? proc_rss_kb_in(f) : -2;
    if (f)
        fclose(f);
    return v;
}

static int64_t cpu(const char *s)
{
    FILE *f = text(s);
    int64_t v = f ? proc_cpu_ticks_in(f) : -2;
    if (f)
        fclose(f);
    return v;
}

static void test_rss(void)
{
    /* /proc/PID/status layout, trimmed; the values are made up */
    CHECK(rss("Name:\thub\nState:\tS (sleeping)\nVmPeak:\t    2440 kB\nVmRSS:\t    1408 kB\n"
              "RssAnon:\t     128 kB\n") == 1408);
    CHECK(rss("Name:\tx\nVmRSS:\t0 kB\n") == 0);
    /* a zombie has no VmRSS line */
    CHECK(rss("Name:\thub\nState:\tZ (zombie)\nThreads:\t1\n") == -1);
    CHECK(rss("") == -1);
    CHECK(rss("VmRSSx:\t5 kB\n") == -1);
}

static void test_cpu(void)
{
    /* /proc/PID/stat layout (values made up): pid (comm) state ppid pgrp session tty tpgid
     * flags minflt cminflt majflt cmajflt utime stime ... */
    CHECK(cpu("120 (hub) S 99 99 1 0 -1 4194560 300 0 2 0 37 12 0 0 20 0 1 0 5000 2498560 352\n") == 49);
    /* a name with spaces and ')' in it */
    CHECK(cpu("7 (a) b ) c) R 1 7 7 0 -1 0 0 0 0 0 1000 234 0 0 20 0 1 0 1 1 1\n") == 1234);
    CHECK(cpu("8 (x) S 1 8 8 0 -1 0 0 0 0 0 0 0 0 0\n") == 0);
    CHECK(cpu("no parens here 1 2 3\n") == -1);
    CHECK(cpu("9 (x) S 1 2\n") == -1); /* cut short */
    CHECK(cpu("") == -1);
}

static void test_live_self(void)
{
    CHECK(proc_read_rss_kb(getpid()) > 0);
    CHECK(proc_read_cpu_ticks(getpid()) >= 0);
    CHECK(proc_read_rss_kb(0x7ffffff0) == -1); /* no such process */
    CHECK(proc_read_cpu_ticks(0x7ffffff0) == -1);
}

int main(void)
{
    RUN(test_rss);
    RUN(test_cpu);
    RUN(test_live_self);
    return unit_done("test_procstat");
}
