#include "supervisor/sockready.h"

#include <string.h>

#define SO_ACCEPTCON_FLAG 0x10000u /* __SO_ACCEPTCON in the Flags column: listening */

bool sock_ready_in(FILE *f, const char *path, bool need_listen)
{
    /* "Num RefCount Protocol Flags Type St Inode Path"; the path is the rest of the line, as
     * bound (it may contain spaces). Lines that don't parse (the header) are skipped. */
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned flags, type, st;
        int at = 0;
        if (sscanf(line, "%*s %*x %*x %x %x %x %*u %n", &flags, &type, &st, &at) != 3 || at == 0)
            continue;
        char *p = line + at;
        p[strcspn(p, "\n")] = '\0';
        if (strcmp(p, path) != 0)
            continue;
        if (!need_listen || (flags & SO_ACCEPTCON_FLAG))
            return true;
    }
    return false;
}

bool sock_ready(const char *path, bool need_listen)
{
    FILE *f = fopen("/proc/net/unix", "re");
    if (!f)
        return false;
    bool ok = sock_ready_in(f, path, need_listen);
    fclose(f);
    return ok;
}
