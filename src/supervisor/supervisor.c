/* supervisor (owner: Jim): mechanism E.
 *
 *   supervisor [-d DIR] --sim
 *
 * --sim is required: it is passed to pumpd, whose SIMULATED relay is the only backend so far.
 * DIR defaults to ~/plant-data and is passed to every child as -d DIR.
 */
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "common/exitcodes.h"
#include "common/paths.h"

static char dir[PATH_MAX];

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
    fprintf(stderr, "supervisor: data dir %s; no children started yet\n", dir);
    return EXIT_OK;
}
