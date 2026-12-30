#include <stdlib.h>
#include <string.h>

#include "crumb.h"
#include "map.h"

#define MIN_SLOTS 4096

static uint64_t mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * 0x9e3779b97f4a7c15u;
    return h ^ h >> 32;
}

uint64_t ba_hash(const void *data, size_t len)
{
    const uint8_t *p = data;
    uint64_t h = len;
    if (len >= 64) {
        typedef uint32_t words __attribute__((vector_size(16)));
        words sum = {1, 2, 3, 4}, v;
        for (; len >= 16; p += 16, len -= 16) {
            memcpy(&v, p, 16);
            sum = (sum ^ v) * 0x9e3779b1u;
            sum ^= sum >> 15;
        }
        uint64_t half[2];
        memcpy(half, &sum, 16);
        h = mix(mix(h, half[0]), half[1]);
    }
    for (; len >= 8; p += 8, len -= 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        h = mix(h, v);
    }
    uint64_t tail = 0;
    memcpy(&tail, p, len);
    return mix(h, tail);
}

uint64_t ba_hash_other(const void *data, size_t len)
{
    typedef uint32_t words __attribute__((vector_size(16)));
    const uint8_t *p = data;
    words sum = {5, 6, 7, 8}, v;
    uint64_t h = ~(uint64_t) len;
    for (; len >= 16; p += 16, len -= 16) {
        memcpy(&v, p, 16);
        sum = (sum + v) * 0x85ebca6bu;
        sum ^= sum >> 13;
    }
    v = (words) {0};
    memcpy(&v, p, len);
    sum = (sum + v) * 0x85ebca6bu;
    uint64_t half[2];
    memcpy(half, &sum, 16);
    return mix(mix(h, half[1]), half[0]);
}

static char *node_key(const struct ba_map *map, struct ba_node *n)
{
    return (char *) (n + 1) + map->value_size;
}

void ba_map_init(struct ba_map *map, size_t value_size, void (*drop)(void *value),
                 size_t (*size)(const void *value))
{
    *map = (struct ba_map) {
        .value_size = (value_size + 15) & ~(size_t) 15, .drop = drop, .size = size,
    };
    for (int i = 0; i < BA_MAP_LOCKS; i++)
        pthread_mutex_init(&map->locks[i], NULL);
}

bool ba_map_grow(struct ba_map *map)
{
    uint32_t cap = map->cap ? map->cap : MIN_SLOTS;
    while (cap < 2 * map->n)
        cap *= 2;
    if (cap == map->cap)
        return true;
    struct ba_node **slots = calloc(cap, sizeof(*slots));
    if (!slots)
        return map->cap;
    for (uint32_t i = 0; i < map->cap; i++) {
        struct ba_node *next;
        for (struct ba_node *n = map->slots[i]; n; n = next) {
            next = n->next;
            n->next = slots[n->hash & (cap - 1)];
            slots[n->hash & (cap - 1)] = n;
        }
    }
    free(map->slots);
    map->slots = slots;
    map->cap = cap;
    return true;
}

static void *find(struct ba_map *map, uint64_t hash, const void *key, size_t len, uint32_t now)
{
    struct ba_node *n = __atomic_load_n(&map->slots[hash & (map->cap - 1)], __ATOMIC_ACQUIRE);
    for (; n; n = n->next) {
        if (n->hash == hash && n->len == len && !memcmp(node_key(map, n), key, len)) {
            ba_map_touch(n + 1, now);
            return n + 1;
        }
    }
    return NULL;
}

void *ba_map_get(struct ba_map *map, const void *key, size_t len, uint32_t now,
                 bool *fresh)
{
    *fresh = false;
    uint64_t hash = ba_hash(key, len);
    void *value = find(map, hash, key, len, now);
    if (value)
        return value;
    pthread_mutex_t *lock = &map->locks[hash % BA_MAP_LOCKS];
    pthread_mutex_lock(lock);
    value = find(map, hash, key, len, now);
    struct ba_node *n = value ? NULL : ba_crumb_zero(sizeof(*n) + map->value_size + len);
    if (!n) {
        pthread_mutex_unlock(lock);
        return value;
    }
    n->hash = hash;
    n->len = len;
    n->born = n->used = now;
    memcpy(node_key(map, n), key, len);
    *fresh = true;
    return n + 1;
}

const void *ba_map_key(const struct ba_map *map, const void *value)
{
    return (const char *) value + map->value_size;
}

void ba_map_publish(struct ba_map *map, void *value)
{
    struct ba_node *n = (struct ba_node *) value - 1, **slot = &map->slots[n->hash & (map->cap - 1)];
    n->next = *slot;
    __atomic_store_n(slot, n, __ATOMIC_RELEASE);
    __atomic_add_fetch(&map->n, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&map->locks[n->hash % BA_MAP_LOCKS]);
}

void ba_map_touch(void *value, uint32_t now)
{
    uint32_t *used = &((struct ba_node *) value - 1)->used;
    if (__atomic_load_n(used, __ATOMIC_RELAXED) != now)
        __atomic_store_n(used, now, __ATOMIC_RELAXED);
}

// Large, and most likely for this frame only: with a drawing cut anew for each frame, all
// that is kept for later is memory that the next frame cannot have.
void ba_map_brief(void *value)
{
    ((struct ba_node *) value - 1)->brief = true;
}

static size_t weight(const struct ba_map *map, struct ba_node *n)
{
    return map->size ? map->size(n + 1) : 1;
}

static size_t sweep(struct ba_map *map, uint32_t now, uint32_t age)
{
    size_t total = 0;
    for (uint32_t i = 0; i < map->cap; i++) {
        struct ba_node **link = &map->slots[i];
        while (*link) {
            struct ba_node *n = *link;
            if (now - n->used <= age) {
                total += weight(map, n);
                link = &n->next;
                continue;
            }
            *link = n->next;
            if (map->drop)
                map->drop(n + 1);
            ba_crumb_free(n);
            map->n--;
        }
    }
    return total;
}

size_t ba_map_tidy(struct ba_map *map, uint32_t now, uint32_t age, uint32_t share)
{
    return ba_map_tidy_brief(map, now, age, age, share);
}

static size_t tidy(struct ba_map *map, uint32_t now, uint32_t age, uint32_t brief,
                   uint32_t other, uint32_t share)
{
    size_t freed = 0;
    if (!map->n)
        return 0;
    uint32_t count = map->cap / share, mask = map->cap - 1, cursor = map->cursor;
    map->cursor += count;
    struct ba_node **slots = map->slots;
    for (uint32_t i = 0; i < count; i++) {
        __builtin_prefetch(slots[(cursor + 6) & mask]);
        struct ba_node **link = &slots[cursor++ & mask];
        while (*link) {
            struct ba_node *n = *link;
            uint32_t idle = now - n->used;
            uint32_t earned = (n->brief ? brief : other) + 4 * (n->used - n->born);
            if (idle <= age && idle <= earned) {
                link = &n->next;
                continue;
            }
            freed += weight(map, n);
            *link = n->next;
            if (map->drop)
                map->drop(n + 1);
            ba_crumb_free(n);
            map->n--;
        }
    }
    return freed;
}

size_t ba_map_tidy_brief(struct ba_map *map, uint32_t now, uint32_t age, uint32_t brief,
                         uint32_t share)
{
    return tidy(map, now, age, brief, brief, share);
}

size_t ba_map_tidy_marked(struct ba_map *map, uint32_t now, uint32_t age, uint32_t brief,
                          uint32_t once, uint32_t share)
{
    return tidy(map, now, age, brief, once, share);
}

size_t ba_map_trim(struct ba_map *map, size_t limit, uint32_t now)
{
    size_t total = sweep(map, now, UINT32_MAX);
    for (uint32_t age = 1024; total > limit && age; age /= 4)
        total = sweep(map, now, age);
    return total;
}

void ba_map_clear(struct ba_map *map)
{
    for (uint32_t i = 0; i < map->cap; i++) {
        struct ba_node *next;
        for (struct ba_node *n = map->slots[i]; n; n = next) {
            next = n->next;
            if (map->drop)
                map->drop(n + 1);
            ba_crumb_free(n);
        }
    }
    free(map->slots);
    map->slots = NULL;
    map->n = map->cap = 0;
}

void ba_map_free(struct ba_map *map)
{
    ba_map_clear(map);
    for (int i = 0; i < BA_MAP_LOCKS; i++)
        pthread_mutex_destroy(&map->locks[i]);
}
