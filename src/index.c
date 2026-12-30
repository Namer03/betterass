#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "index.h"
#include "map.h"
#include "num.h"

struct keyed {
    uint64_t key;
    int i;
};

static long long event_end(const ASS_Event *e)
{
    return e->Start + e->Duration;
}

static struct keyed *sort_keyed(struct keyed *v, struct keyed *spare, int n)
{
    uint64_t low = UINT64_MAX, high = 0;
    for (int i = 0; i < n; i++) {
        low = v[i].key < low ? v[i].key : low;
        high = v[i].key > high ? v[i].key : high;
    }
    for (int shift = 0; shift < 64 && (high - low) >> shift; shift += 11) {
        int at[2048] = {0}, sum = 0;
        for (int i = 0; i < n; i++)
            at[(v[i].key - low) >> shift & 2047]++;
        for (int i = 0; i < 2048; i++) {
            int count = at[i];
            at[i] = sum;
            sum += count;
        }
        for (int i = 0; i < n; i++)
            spare[at[(v[i].key - low) >> shift & 2047]++] = v[i];
        struct keyed *swap = v;
        v = spare;
        spare = swap;
    }
    return v;
}

static void refresh_ends(struct ba_index *x, const ASS_Event *events, int from, int to)
{
    for (int i = from; i < to; i++)
        x->max_end[x->leaves + i] = event_end(&events[x->order[i]]);
    from += x->leaves;
    to += x->leaves - 1;
    while (from <= to && from > 1) {
        from /= 2;
        to /= 2;
        for (int i = from; i <= to; i++) {
            long long a = x->max_end[2 * i], b = x->max_end[2 * i + 1];
            x->max_end[i] = a > b ? a : b;
        }
    }
}

void ba_index_free(struct ba_index *x)
{
    free(x->order);
    free(x->max_end);
    *x = (struct ba_index) {0};
}

static bool rebuild(struct ba_index *x, const ASS_Track *t)
{
    int n = t->n_events;
    ba_index_free(x);
    x->leaves = 1;
    while (x->leaves < n)
        x->leaves *= 2;
    struct keyed *room = malloc(2 * (size_t) n * sizeof(*room));
    x->order = malloc(x->leaves * sizeof(*x->order));
    x->max_end = malloc(2 * (size_t) x->leaves * sizeof(*x->max_end));
    if (!room || !x->order || !x->max_end) {
        free(room);
        ba_index_free(x);
        return false;
    }
    for (int i = 0; i < n; i++)
        room[i] = (struct keyed) {(uint64_t) t->events[i].Start ^ 1ull << 63, i};
    const struct keyed *sorted = sort_keyed(room, room + n, n);
    for (int i = 0; i < n; i++)
        x->order[i] = sorted[i].i;
    free(room);
    for (int i = 0; i < 2 * x->leaves; i++)
        x->max_end[i] = LLONG_MIN;
    refresh_ends(x, t->events, 0, n);
    x->n = n;
    x->generation = t->parser_priv->generation;
    x->checked = true;
    return true;
}

static bool still_true(const struct ba_index *x, const ASS_Event *events, int from, int to)
{
    long long last = LLONG_MIN;
    for (int i = from; i < to; i++) {
        const ASS_Event *e = &events[x->order[i]];
        if (e->Start < last || event_end(e) != x->max_end[x->leaves + i])
            return false;
        last = e->Start;
    }
    return true;
}

static void insert(struct ba_index *x, const ASS_Event *events, int i)
{
    int at = x->n++;
    for (; at > 0 && events[x->order[at - 1]].Start > events[i].Start; at--)
        x->order[at] = x->order[at - 1];
    x->order[at] = i;
    refresh_ends(x, events, at, x->n);
}

// The same for many that do not go to the end, as after a jump back: each on its own would
// move everything behind it, tens of thousands of lines for each new one.
static bool merge(struct ba_index *x, const ASS_Event *events, int n)
{
    int had = x->n, more = n - had, old = had - 1, at = n - 1;
    struct keyed *room = malloc(2 * (size_t) more * sizeof(*room));
    if (!room)
        return false;
    for (int i = 0; i < more; i++)
        room[i] = (struct keyed) {(uint64_t) events[had + i].Start ^ 1ull << 63, had + i};
    const struct keyed *sorted = sort_keyed(room, room + more, more);
    for (int i = more - 1; i >= 0; at--) {
        if (old >= 0 && events[x->order[old]].Start > events[sorted[i].i].Start)
            x->order[at] = x->order[old--];
        else
            x->order[at] = sorted[i--].i;
    }
    free(room);
    x->n = n;
    refresh_ends(x, events, at + 1, n);
    return true;
}

#define LOOK_AT 256

static bool update(struct ba_index *x, const ASS_Track *t)
{
    if (!x->order || x->generation != t->parser_priv->generation || x->n > t->n_events ||
        t->n_events > x->leaves)
        return rebuild(x, t);
    // players also swap the lines of small tracks without a word
    // Players that read a file bit by bit add lines all the time: tens of thousands are
    // not looked at for each, only some in turn.
    int from = 0, to = x->n;
    if (x->checked && x->n > LOOK_AT) {
        from = x->looked < x->n ? x->looked : 0;
        to = x->n == t->n_events ? from : x->n - from < LOOK_AT ? x->n : from + LOOK_AT;
        x->looked = to;
    }
    if (!still_true(x, t->events, from, to))
        return rebuild(x, t);
    x->checked = true;
    if (t->n_events - x->n > 4 && x->n &&
        t->events[x->n].Start < t->events[x->order[x->n - 1]].Start)
        return merge(x, t->events, t->n_events) || rebuild(x, t);
    while (x->n < t->n_events)
        insert(x, t->events, x->n);
    return true;
}

#define CHAIN_MS 100    // a line of one picture, or of two or three
#define CHAINS 4096
#define CHAIN_TEXT 4096 // longer ones are drawings that are cut anew for each picture
#define CHAIN_GAP 20    // times are written in 10 ms steps

struct ba_track_end {
    uint64_t hash;
    int event;
    bool twice;         // two at the same time: which of them goes on is not known
    double x, y;
};

void ba_motion_free(struct ba_motion *m)
{
    free(m->ends);
    free(m->speed);
    *m = (struct ba_motion) {0};
}

// Hashes the line without the numbers of its \pos and \org. False if it has no \pos.
static bool chain_key(const ASS_Event *e, uint64_t *hash, double *x, double *y)
{
    const char *from = e->Text, *at = from;
    bool found = false;
    int head[] = {e->Layer, e->Style, e->MarginL, e->MarginR, e->MarginV};
    uint64_t h = ba_hash(head, sizeof(head));
    while ((at = strchr(at, '\\'))) {
        at++;
        bool pos = !strncmp(at, "pos(", 4);
        if (!pos && strncmp(at, "org(", 4))
            continue;
        at += 4;
        uint64_t part[2] = {h, ba_hash(from, at - from)};
        h = ba_hash(part, sizeof(part));
        const char *end = strchr(at, ')');
        if (!end)
            return false;
        if (pos) {
            const char *p = at;
            *x = ba_strtod(p, &p);
            while (*p == ' ')
                p++;
            if (found || *p++ != ',')
                return false;
            *y = ba_strtod(p, &p);
            found = true;
        }
        from = at = end;
    }
    uint64_t part[2] = {h, ba_hash(from, strlen(from))};
    *hash = ba_hash(part, sizeof(part));
    return found;
}

static void follow(struct ba_motion *m, const ASS_Track *t, int i)
{
    const ASS_Event *e = &t->events[i];
    m->speed[i][0] = m->speed[i][1] = 0;
    struct ba_track_end now = {.event = i};
    if (e->Duration <= 0 || e->Duration > CHAIN_MS || !e->Text ||
        strnlen(e->Text, CHAIN_TEXT) == CHAIN_TEXT || !chain_key(e, &now.hash, &now.x, &now.y))
        return;
    struct ba_track_end *end = &m->ends[now.hash % CHAINS];
    if (end->hash == now.hash) {
        const ASS_Event *last = &t->events[end->event];
        long long gap = e->Start - last->Start - last->Duration;
        now.twice = e->Start == last->Start;
        if (gap >= -CHAIN_GAP && gap <= CHAIN_GAP && e->Start > last->Start && !end->twice) {
            // one picture of 40 or 42 ms is written as 40 or 50
            double ms = e->Start - last->Start < 60 ? 40 : e->Start - last->Start;
            m->speed[i][0] = fabs(now.x - end->x) / ms;
            m->speed[i][1] = fabs(now.y - end->y) / ms;
            if (!m->speed[end->event][0] && !m->speed[end->event][1])
                memcpy(m->speed[end->event], m->speed[i], sizeof(*m->speed));
        }
    }
    *end = now;
}

static void follow_all(struct ba_motion *m, const ASS_Track *t)
{
    if (m->generation != t->parser_priv->generation || m->n > t->n_events) {
        m->n = 0;
        m->generation = t->parser_priv->generation;
        if (m->ends)
            memset(m->ends, 0, CHAINS * sizeof(*m->ends));
    }
    if (m->n == t->n_events)
        return;
    if (!m->ends && !(m->ends = calloc(CHAINS, sizeof(*m->ends))))
        return;
    if (m->cap < t->n_events) {
        void *room = realloc(m->speed, t->max_events * sizeof(*m->speed));
        if (!room)
            return;
        m->speed = room;
        m->cap = t->max_events;
    }
    while (m->n < t->n_events)
        follow(m, t, m->n++);
}

const struct ba_index *ba_index_of(ASS_Track *t)
{
    struct parser_priv *pp = t->parser_priv;
    if (!t->n_events)
        return NULL;
    pthread_mutex_lock(&pp->index_lock);
    bool ok = update(&pp->index, t);
    follow_all(&pp->motion, t);
    pthread_mutex_unlock(&pp->index_lock);
    return ok ? &pp->index : NULL;
}

int ba_index_started(const struct ba_index *x, const ASS_Track *t, long long now)
{
    int lo = 0, hi = x->n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (t->events[x->order[mid]].Start <= now)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}
