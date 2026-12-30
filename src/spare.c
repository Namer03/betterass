#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "crumb.h"
#include "spare.h"
#include "sys.h"

#define ALIGN 64
#define LEAST_LIST 4096
#define SMALLEST 9
#define PAGED ((size_t) 1 << 16)
#define STEPS 4
#define CLASSES (19 * STEPS)
#define ROOMIER 3
#define MOST ((size_t) 96 << 20)
#define APP_FROM ((size_t) 128 << 10)   // smaller ones are never the app's
#define LEAST ((size_t) 24 << 20)       // stays for the next heavy scene, on a TV with 1.7 GB
#define LEAST_SMALL ((size_t) 12 << 20) // the same if the app keeps the large ones

static void *(*app_get)(size_t size);
static int (*app_give)(void *px, size_t size);

static struct {
    pthread_mutex_t lock;
    void **list[CLASSES];
    int n[CLASSES], cap[CLASSES], idle[CLASSES];
    size_t held;
    int users;
} spares = {.lock = PTHREAD_MUTEX_INITIALIZER};

static size_t class_size(int c)
{
    return (size_t) (STEPS + c % STEPS) << (SMALLEST - 2 + c / STEPS);
}

static int class_of(size_t size)
{
    if (size > class_size(CLASSES - 1))
        return -1;
    int c = 0;
    while (class_size(c + STEPS) <= size)
        c += STEPS;
    while (class_size(c) < size)
        c++;
    return c;
}

void ba_spare_source(void *(*get)(size_t size), int (*give)(void *px, size_t size))
{
    __atomic_store_n(&app_give, give, __ATOMIC_RELEASE);
    __atomic_store_n(&app_get, get, __ATOMIC_RELEASE);
}

// A crumb whose pixels begin on a line of the cache; the byte before them says how far in.
static void *small_room(size_t size)
{
    uint8_t *p = ba_crumb_get(size + ALIGN);
    if (!p)
        return NULL;
    size_t in = ALIGN - (uintptr_t) p % ALIGN;
    p[in - 1] = in;
    return p + in;
}

static void free_small_room(uint8_t *px)
{
    ba_crumb_free(px - px[-1]);
}

void *ba_spare_pages(size_t size, bool ours)
{
    void *(*get)(size_t) = __atomic_load_n(&app_get, __ATOMIC_ACQUIRE);
    void *px = get && !ours ? get(size) : NULL;
    return px ? px : ba_pages_alloc(size);
}

void ba_spare_pages_free(void *px, size_t size)
{
    int (*give)(void *, size_t) = __atomic_load_n(&app_give, __ATOMIC_ACQUIRE);
    if (!give || !give(px, size))
        ba_pages_free(px, size);
}

static void *get_room(size_t size)
{
    void *(*get)(size_t) = __atomic_load_n(&app_get, __ATOMIC_ACQUIRE);
    void *px = get && size >= APP_FROM ? get(size) : NULL;
    if (px)
        return px;
    return size < PAGED ? small_room(size) : ba_pages_alloc(size);
}

static void free_room(void *px, size_t size)
{
    int (*give)(void *, size_t) = __atomic_load_n(&app_give, __ATOMIC_ACQUIRE);
    if (give && size >= APP_FROM && give(px, size))
        return;
    if (size < PAGED)
        free_small_room(px);
    else
        ba_pages_free(px, size);
}

static void *take(int c)
{
    if (!spares.n[c])
        return NULL;
    void *px = spares.list[c][--spares.n[c]];
    spares.held -= class_size(c);
    if (spares.n[c] < spares.idle[c])
        spares.idle[c] = spares.n[c];
    return px;
}

static void release(int c, int n)
{
    while (n-- > 0)
        free_room(take(c), class_size(c));
}

void ba_spare_open(void)
{
    pthread_mutex_lock(&spares.lock);
    spares.users++;
    pthread_mutex_unlock(&spares.lock);
}

void ba_spare_close(void)
{
    pthread_mutex_lock(&spares.lock);
    if (!--spares.users) {
        for (int c = 0; c < CLASSES; c++) {
            release(c, spares.n[c]);
            free(spares.list[c]);
            spares.list[c] = NULL;
            spares.cap[c] = 0;
        }
        ba_crumb_trim();
    }
    pthread_mutex_unlock(&spares.lock);
}

// What nobody took since the last time goes back, except for an amount that a scene
// after a quiet stretch, or after a jump, would have to have made and cleared anew.
void ba_spare_tidy(void)
{
    bool shared = __atomic_load_n(&app_get, __ATOMIC_ACQUIRE);
    size_t least = ba_memory_share(shared ? LEAST_SMALL : LEAST);
    pthread_mutex_lock(&spares.lock);
    size_t kept = 0;
    for (int c = 0; c < CLASSES; c++)
        if (!shared || class_size(c) < APP_FROM)
            kept += spares.n[c] * class_size(c);
    for (int c = 0; c < CLASSES; c++) {
        int n = spares.idle[c];
        if (!shared || class_size(c) < APP_FROM) {
            size_t over = kept > least ? (kept - least) / class_size(c) : 0;
            n = (size_t) n > over ? (int) over : n;
            kept -= n * class_size(c);
        }
        release(c, n);
        spares.idle[c] = spares.n[c];
    }
    pthread_mutex_unlock(&spares.lock);
}

uint8_t *ba_spare_get(size_t size, size_t *room)
{
    *room = size;
    int c = class_of(size), fit = c;
    if (c < 0)
        return ba_aligned_alloc(ALIGN, size);
    pthread_mutex_lock(&spares.lock);
    while (fit < CLASSES - 1 && fit < c + ROOMIER && !spares.n[fit])
        fit++;
    uint8_t *px = take(fit);
    pthread_mutex_unlock(&spares.lock);
    *room = class_size(px ? fit : c);
    return px ? px : get_room(*room);
}

static bool fits(int c)
{
    if (spares.n[c] < spares.cap[c])
        return true;
    int cap = spares.cap[c] ? 2 * spares.cap[c] : 64;
    void **v = realloc(spares.list[c], cap * sizeof(*v));
    if (!v)
        return false;
    spares.list[c] = v;
    spares.cap[c] = cap;
    return true;
}

void ba_spare_put(uint8_t *px, size_t room)
{
    int c = px ? class_of(room) : -1;
    if (c < 0) {
        ba_aligned_free(px);
        return;
    }
    pthread_mutex_lock(&spares.lock);
    bool keep = spares.users && spares.held + class_size(c) <= MOST && fits(c);
    if (keep) {
        spares.list[c][spares.n[c]++] = px;
        spares.held += class_size(c);
    }
    pthread_mutex_unlock(&spares.lock);
    if (!keep)
        free_room(px, class_size(c));
}

bool ba_spare_grow(void *list, size_t *room, size_t need, size_t used)
{
    if (need <= *room)
        return true;
    void **slot = list;
    size_t got, want = need > 2 * *room ? need : 2 * *room;
    uint8_t *px = ba_spare_get(want > LEAST_LIST ? want : LEAST_LIST, &got);
    if (!px)
        return false;
    if (used)
        memcpy(px, *slot, used);
    if (*slot)
        ba_spare_put(*slot, *room);
    *slot = px;
    *room = got;
    return true;
}
