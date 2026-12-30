#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void ba_spare_open(void);
void ba_spare_close(void);
void ba_spare_tidy(void);
void ba_spare_source(void *(*get)(size_t size), int (*give)(void *px, size_t size));
// Fresh pages, from the app if it gives some: it can have them made by a thread that nothing
// holds up. `ours`: map them here, for what may stay half empty.
void *ba_spare_pages(size_t size, bool ours);
void ba_spare_pages_free(void *px, size_t size);
uint8_t *ba_spare_get(size_t size, size_t *room);
void ba_spare_put(uint8_t *px, size_t room);
// A list for the moment: at least `need` bytes, the first `used` ones as they were.
bool ba_spare_grow(void *list, size_t *room, size_t need, size_t used);
