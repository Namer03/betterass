#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "crumb.h"
#include "spare.h"

// The C library lets the heap of a thread grow page by page, with a system call for each:
// 40 to 140 a frame in a scene full of new signs. Each of them locks the memory map of the
// whole process, and a graphics driver that needs the map for its pictures waits for it.
// Here it grows by a slab at a time. A page costs nothing until it is used.
#define SLAB (512 << 10)
#define SPARE 8                 // empty slabs that stay for the next scene
#define LEAST_BITS 6            // the smallest size is 64 bytes, then four steps to twice that
#define CLASSES 42              // up to 80 kB, larger ones come from the C library

#if defined(__SANITIZE_ADDRESS__)
#define PLAIN 1                 // so that it sees every single one
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define PLAIN 1
#endif
#endif
#ifndef PLAIN
#define PLAIN 0
#endif

struct crumb {
    union {
        struct {
            struct slab *of;    // NULL: from the C library
            size_t room;
        };
        double as_malloc[2];    // what follows is aligned as malloc() does it, at least
    };
};

struct slab {
    struct slab *next, *prev;   // of its class, those with room
    struct free_crumb *free;
    uint32_t cut, live;         // bytes handed out at least once, pieces in use
    int c;
};

struct free_crumb {
    struct crumb head;
    struct free_crumb *next;
};

static struct {
    pthread_mutex_t lock[CLASSES];
    struct slab *open[CLASSES];
    int n_slabs[CLASSES];
    pthread_mutex_t spare_lock;
    struct slab *spare;
    int n_spare;
    pthread_once_t once;
} all = {.spare_lock = PTHREAD_MUTEX_INITIALIZER, .once = PTHREAD_ONCE_INIT};

static void set_up(void)
{
    for (int c = 0; c < CLASSES; c++)
        pthread_mutex_init(&all.lock[c], NULL);
}

static size_t size_of(int c)
{
    return (size_t) (4 + (c & 3)) << (LEAST_BITS - 2 + (c >> 2));
}

static int class_of(size_t size)
{
    if (size <= (size_t) 1 << LEAST_BITS)
        return 0;
    int top = 31 - __builtin_clz((uint32_t) size - 1);  // 2^top < size <= 2^(top + 1)
    int c = 4 * (top - LEAST_BITS) + (int) (((size - 1) >> (top - 2)) & 3) + 1;
    return c;
}

static struct slab *new_slab(int c)
{
    pthread_mutex_lock(&all.spare_lock);
    struct slab *s = all.spare;
    if (s) {
        all.spare = s->next;
        all.n_spare--;
    }
    pthread_mutex_unlock(&all.spare_lock);
    // The first of a class often stays half empty: only the pages it needs. The next ones
    // fill up at once, by a thread that may lose its core with the memory map locked.
    if (!s)
        s = ba_spare_pages(SLAB, !all.n_slabs[c]);
    if (s)
        *s = (struct slab) {.c = c, .cut = (sizeof(*s) + 15) & ~15u};
    return s;
}

static void old_slab(struct slab *s)
{
    pthread_mutex_lock(&all.spare_lock);
    bool keep = all.n_spare < SPARE;
    if (keep) {
        s->next = all.spare;
        all.spare = s;
        all.n_spare++;
    }
    pthread_mutex_unlock(&all.spare_lock);
    if (!keep)
        ba_spare_pages_free(s, SLAB);
}

static void link_in(struct slab *s)
{
    s->prev = NULL;
    s->next = all.open[s->c];
    if (s->next)
        s->next->prev = s;
    all.open[s->c] = s;
}

static void take_out(struct slab *s)
{
    if (s->prev)
        s->prev->next = s->next;
    else
        all.open[s->c] = s->next;
    if (s->next)
        s->next->prev = s->prev;
}

static bool is_full(const struct slab *s)
{
    return !s->free && s->cut + size_of(s->c) > SLAB;
}

void *ba_crumb_get(size_t size)
{
    if (size > SIZE_MAX / 2)
        return NULL;
    size_t need = size + sizeof(struct crumb);
    struct crumb *p;
    if (PLAIN || need > size_of(CLASSES - 1)) {
        p = malloc(need);
        if (!p)
            return NULL;
        p->of = NULL;
        p->room = size;
        return p + 1;
    }
    pthread_once(&all.once, set_up);
    int c = class_of(need);
    pthread_mutex_lock(&all.lock[c]);
    struct slab *s = all.open[c];
    if (!s) {
        s = new_slab(c);
        if (!s) {
            pthread_mutex_unlock(&all.lock[c]);
            return NULL;
        }
        all.n_slabs[c]++;
        link_in(s);
    }
    if (s->free) {
        p = &s->free->head;
        s->free = s->free->next;
    } else {
        p = (struct crumb *) ((char *) s + s->cut);
        s->cut += size_of(c);
    }
    s->live++;
    if (is_full(s))
        take_out(s);
    pthread_mutex_unlock(&all.lock[c]);
    p->of = s;
    p->room = size_of(c) - sizeof(*p);
    return p + 1;
}

void *ba_crumb_zero(size_t size)
{
    void *p = ba_crumb_get(size);
    if (p)
        memset(p, 0, size);
    return p;
}

void ba_crumb_free(void *ptr)
{
    if (!ptr)
        return;
    struct crumb *p = (struct crumb *) ptr - 1;
    struct slab *s = p->of;
    if (!s) {
        free(p);
        return;
    }
    int c = s->c;
    pthread_mutex_lock(&all.lock[c]);
    bool was_full = is_full(s);
    struct free_crumb *f = (struct free_crumb *) p;
    f->next = s->free;
    s->free = f;
    bool empty = !--s->live;
    if (was_full && !empty)
        link_in(s);
    else if (!was_full && empty)
        take_out(s);
    all.n_slabs[c] -= empty;
    pthread_mutex_unlock(&all.lock[c]);
    if (empty)
        old_slab(s);
}

void *ba_crumb_resize(void *old, size_t size)
{
    if (!old)
        return ba_crumb_get(size);
    struct crumb *p = (struct crumb *) old - 1;
    if (size <= p->room)
        return old;
    void *grown = ba_crumb_get(size);
    if (grown) {
        memcpy(grown, old, p->room);
        ba_crumb_free(old);
    }
    return grown;
}

// Gives the empty slabs back.
void ba_crumb_trim(void)
{
    pthread_mutex_lock(&all.spare_lock);
    struct slab *s = all.spare;
    all.spare = NULL;
    all.n_spare = 0;
    pthread_mutex_unlock(&all.spare_lock);
    while (s) {
        struct slab *next = s->next;
        ba_spare_pages_free(s, SLAB);
        s = next;
    }
}
