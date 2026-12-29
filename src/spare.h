#pragma once

#include <stddef.h>
#include <stdint.h>

void ba_spare_open(void);
void ba_spare_close(void);
void ba_spare_tidy(void);
void ba_spare_source(void *(*get)(size_t size), int (*give)(void *px, size_t size));
uint8_t *ba_spare_get(size_t size, size_t *room);
void ba_spare_put(uint8_t *px, size_t room);
