/* Per-process numbers for the soak log, from /proc (Linux only). Each reader takes an open
 * FILE so the tests can feed it fixture text; proc_read_* open the real file. */
#ifndef PLANT_PROCSTAT_H
#define PLANT_PROCSTAT_H

#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

/* VmRSS in kB from /proc/PID/status text. -1 if the line is missing (e.g. a zombie). */
long proc_rss_kb_in(FILE *f);

/* utime + stime in clock ticks from /proc/PID/stat text (fields 14 and 15). The command name in
 * field 2 is in parentheses and may itself contain spaces and ')', so the fields are counted
 * from the LAST ')'. -1 if the text doesn't parse. */
int64_t proc_cpu_ticks_in(FILE *f);

/* The same for a live process: open /proc/PID/{status,stat}. -1 if it can't be read. */
long proc_read_rss_kb(pid_t pid);
int64_t proc_read_cpu_ticks(pid_t pid);

#endif
