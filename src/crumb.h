#pragma once

#include <stddef.h>

// Memory for the small things that are kept by the thousand: outlines, compiled lines,
// nodes of the maps. Only for what ba_crumb_free() gives back.
void *ba_crumb_get(size_t size);
void *ba_crumb_zero(size_t size);
void *ba_crumb_resize(void *old, size_t size);  // as realloc()
void ba_crumb_free(void *p);
void ba_crumb_trim(void);
