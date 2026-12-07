/* plantweb's page: one self-contained HTML document (inline style, no scripts, no images, nothing
 * loaded from anywhere else). docs/plantweb.md. */
#ifndef PLANT_WEBPAGE_H
#define PLANT_WEBPAGE_H

#include <stddef.h>

#include "web/webstate.h"

/* Renders the page for what ws holds now into out (n bytes). Returns its length, or 0 if it
 * didn't fit. Reads nothing itself except whether a hub holds the log's LOCK. */
size_t web_render(char *out, size_t n, const struct webstate *ws);

#endif
