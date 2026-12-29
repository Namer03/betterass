#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ba_node {
    struct ba_node *next;
    uint64_t hash;
    uint32_t len;
    uint32_t born, used;
};

#define BA_MAP_LOCKS 64

struct ba_map {
    struct ba_node **slots;
    uint32_t n, cap;
    uint32_t value_size;
    uint32_t cursor;
    void (*drop)(void *value);
    size_t (*size)(const void *value);
    pthread_mutex_t locks[BA_MAP_LOCKS];
};

uint64_t ba_hash(const void *data, size_t len);
void ba_map_init(struct ba_map *map, size_t value_size, void (*drop)(void *value),
                 size_t (*size)(const void *value));
bool ba_map_grow(struct ba_map *map);
void *ba_map_get(struct ba_map *map, const void *key, size_t len, uint32_t now,
                 bool *fresh);
const void *ba_map_key(const struct ba_map *map, const void *value);
void ba_map_publish(struct ba_map *map, void *value);
void ba_map_touch(void *value, uint32_t now);
size_t ba_map_tidy(struct ba_map *map, uint32_t now, uint32_t age, uint32_t share);
size_t ba_map_tidy_brief(struct ba_map *map, uint32_t now, uint32_t age, uint32_t brief,
                         uint32_t share);
size_t ba_map_trim(struct ba_map *map, size_t limit, uint32_t now);
void ba_map_clear(struct ba_map *map);
void ba_map_free(struct ba_map *map);
