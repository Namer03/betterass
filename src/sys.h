#pragma once

#include <stddef.h>
#include <stdio.h>

int ba_cpus(void);
double ba_clock_ms(void);
char *ba_strndup(const char *s, size_t n);
void *ba_aligned_alloc(size_t align, size_t size);
void ba_aligned_free(void *p);
size_t ba_memory_share(size_t bytes);   // of a TV with 1.7 GB; less if there is less
void *ba_pages_alloc(size_t size);
void ba_pages_free(void *p, size_t size);
FILE *ba_fopen(const char *path);
void ba_list_dir(const char *path, void (*visit)(void *ctx, const char *name), void *ctx);
