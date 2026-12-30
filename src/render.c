#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "crumb.h"
#include "index.h"
#include "num.h"
#include "render.h"
#include "spare.h"
#include "sys.h"

#define SHAPE_LIMIT 20000
#define MASK_LIMIT ((size_t) 160 << 20)
#define AHEAD_MS 500
#define AHEAD_SHARE 0.2
#define IDLE_SHARE 0.015
#define FRAME_SHARE 0.8
#define SOON 5
#define LEAST_AHEAD 4
#define HEAVY 1.5
#define LIGHT_SHARE 0.06
#define PROGRAM_LIMIT 20000
#define KEEP_FRAMES 16
#define KEEP_BRIEF 2
#define KEEP_ONCE 24     // letters that were seen in one frame only: some shake, and come back
#define COUNTED 6
#define SWEEPS 11
#define SPARE_FRAMES 64
#define FORGET_FRAMES 240
#define FORGET_LINES 60     // signs drawn frame by frame have new lines all the time
#define BATCH 8
#define CLIP_ROOM 64

bool ba_vec_reserve(void *vec, int n, size_t size)
{
    BA_VEC(char) *v = vec;
    if (n <= v->cap)
        return true;
    int cap = v->cap * 2 > n ? v->cap * 2 : n < 16 ? 16 : n;
    char *p = realloc(v->v, cap * size);
    if (!p)
        return false;
    v->v = p;
    v->cap = cap;
    return true;
}

static struct ba_program **program_of(ASS_Renderer *r, const char *text)
{
    bool fresh;
    size_t len = strlen(text);
    struct ba_program **slot = ba_map_get(&r->programs, text, len + 1,
                                          r->frame, &fresh);
    if (fresh) {
        if (len >= LONG_TEXT)
            ba_map_brief(slot);
        *slot = ba_compile(ba_map_key(&r->programs, slot), len);
        ba_map_publish(&r->programs, slot);
    }
    return slot;
}

static bool positioned(ASS_Renderer *r, const ASS_Event *event)
{
    struct ba_program **slot = event->Text ? program_of(r, event->Text) : NULL;
    const struct ba_program *p = slot ? *slot : NULL;
    for (uint32_t i = 0; p && i < p->n_ops; i++) {
        if (p->ops[i].code >= OP_POS && p->ops[i].code <= OP_ORG)
            return true;
    }
    return false;
}

static void collect(ASS_Renderer *r, const struct ba_index *x, int node, int from, int size,
                    int end, long long after)
{
    if (from >= end || x->max_end[node] <= after)
        return;
    if (size == 1) {
        int *slot = ba_push(&r->active);
        if (slot)
            *slot = x->order[from];
        return;
    }
    collect(r, x, 2 * node, from, size / 2, end, after);
    collect(r, x, 2 * node + 1, from + size / 2, size / 2, end, after);
}

static void find_overlapping(ASS_Renderer *r, long long after)
{
    ASS_Track *t = r->track;
    r->active.n = 0;
    const struct ba_index *x = ba_index_of(t);
    if (x)
        collect(r, x, 1, 0, x->leaves, ba_index_started(x, t, r->now), after);
}

static uint64_t fold(uint64_t h, const void *data, size_t len)
{
    const char *p = data;
    for (; len >= 8; p += 8, len -= 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        h = (h ^ v) * 0x9e3779b97f4a7c15u;
        h ^= h >> 29;
    }
    return h;
}

static void free_kept(struct ba_kept **k)
{
    if (*k) {
        ba_crumb_free((*k)->draws);
        ba_crumb_free((*k)->looks.v);
    }
    ba_crumb_free(*k);
    *k = NULL;
}

static void drop_kept(ASS_Renderer *r)
{
    for (int i = 0; i < r->kept.n; i++)
        free_kept(&r->kept.v[i]);
    r->kept.n = 0;
}

static void check_kept(ASS_Renderer *r)
{
    const ASS_Track *t = r->track;
    uint64_t id[] = {
        (uintptr_t) t, t->parser_priv->generation,
        r->config, t->parser_priv->features, r->set.use_margins, r->set.shaper,
        t->PlayResX, t->PlayResY, t->LayoutResX, t->LayoutResY, t->WrapStyle,
        t->ScaledBorderAndShadow, t->Kerning, (uintptr_t) t->Language, 0, 0,
    };
    memcpy(&id[14], &r->par, 8);
    memcpy(&id[15], &r->set.line_spacing, 8);
    uint64_t h = fold(1, id, sizeof(id));
    h = fold(h, t->styles, t->n_styles * sizeof(*t->styles));
    if (h != r->kept_for)
        drop_kept(r);
    r->kept_for = h;
    if (r->kept.n >= t->n_events)       // a snapshot can have fewer lines than the last
        return;
    int had = r->kept.n;
    if (!ba_vec_reserve(&r->kept, t->n_events, sizeof(*r->kept.v)))
        return;
    memset(r->kept.v + had, 0, (t->n_events - had) * sizeof(*r->kept.v));
    r->kept.n = t->n_events;
}

static void tidy_kept(ASS_Renderer *r)
{
    for (int i = 0; i < r->kept.n / 256 + 1 && r->kept.n; i++) {
        struct ba_kept **k = &r->kept.v[r->kept_cursor++ % (unsigned) r->kept.n];
        if (*k && r->frame - (*k)->seen > FORGET_LINES)
            free_kept(k);
    }
}

static struct ba_kept *kept_of(ASS_Renderer *r, const ASS_Event *e)
{
    int i = e - r->track->events;
    if (i >= r->kept.n)
        return NULL;
    struct ba_kept *k = r->kept.v[i];
    if (!k)
        k = r->kept.v[i] = ba_crumb_zero(sizeof(*k));
    if (!k)
        return NULL;
    size_t same = offsetof(ASS_Event, render_priv);
    if (memcmp(&k->event, e, same)) {
        memcpy(&k->event, e, same);
        k->live = k->posed = false;
        k->prog = NULL;
    }
    if (r->frame - k->seen > KEEP_BRIEF)        // it may be gone
        k->prog = NULL;
    if (k->prog)
        ba_map_touch(k->prog, r->frame);
    k->seen = r->frame;
    return k;
}

static bool in_reach(const ASS_Renderer *r, const struct ba_kept *k)
{
    return k->used + 1 >= r->trimmed && r->frame - k->used <= KEEP_BRIEF;
}

static bool reuse(struct ba_desk *desk, struct ba_kept *k)
{
    ASS_Renderer *r = desk->r;
    if (!ba_vec_reserve(&desk->draws, desk->draws.n + k->sprite.n, sizeof(*desk->draws.v)))
        return false;
    struct ba_sprite *sp = ba_push(&desk->sprites);
    if (!sp)
        return false;
    *sp = k->sprite;
    sp->first = desk->draws.n;
    if (sp->vclip)
        ba_map_touch(sp->vclip, r->frame);
    for (int i = 0; i < sp->n; i++) {
        ba_map_touch(k->draws[i].mask, r->frame);
        desk->draws.v[desk->draws.n++] = k->draws[i];
    }
    k->used = r->frame;
    return true;
}

static bool same_shape(const struct ba_look *a, const struct ba_look *b)
{
    size_t rest = offsetof(struct ba_look, be);
    return !memcmp(a, b, offsetof(struct ba_look, c)) &&
           !memcmp(&a->be, &b->be, offsetof(struct ba_look, fade) - rest);
}

static bool recolor(struct ba_desk *desk, struct ba_kept *k, const struct ba_eval *s)
{
    ASS_Renderer *r = desk->r;
    if (!k->posed || !in_reach(r, k) || k->looks.n != desk->looks.n)
        return false;
    struct ba_pose pose = ba_pose_of(s);
    if (memcmp(&pose, &k->pose, sizeof(pose)))
        return false;
    for (int i = 0; i < k->looks.n; i++) {
        if (!same_shape(&k->looks.v[i], &desk->looks.v[i]))
            return false;
    }
    k->live = k->posed = false;
    for (int i = 0; i < k->sprite.n; i++) {
        if (!ba_repaint(&k->draws[i], desk->looks.v))
            return false;
    }
    k->posed = true;
    k->from = r->now;
    k->until = s->until;
    k->live = s->until > r->now + 1;
    return reuse(desk, k);
}

static void keep(struct ba_desk *desk, struct ba_kept *k, const struct ba_eval *s)
{
    ASS_Renderer *r = desk->r;
    const struct ba_sprite *sp = &desk->sprites.v[desk->sprites.n - 1];
    k->live = k->posed = false;
    if (s->until <= r->now + 1 && (sp->varies || sp->sheet))
        return;
    if (sp->n > k->cap) {
        struct ba_draw *d = ba_crumb_resize(k->draws, sp->n * sizeof(*d));
        if (!d)
            return;
        k->draws = d;
        k->cap = sp->n;
    }
    for (int i = 0; i < sp->n; i++) {
        k->draws[i] = desk->draws.v[sp->first + i];
        k->draws[i].fresh = k->draws[i].fresh_rim = false;
        k->draws[i].n = 0;
        if (!k->draws[i].mask)
            return;
    }
    k->sprite = *sp;
    k->from = r->now;
    k->until = s->until;
    k->used = r->frame;
    k->live = s->until > r->now + 1;
    if (sp->varies || sp->sheet)
        return;
    if (desk->looks.n > k->looks.cap) {
        struct ba_look *v = ba_crumb_resize(k->looks.v, desk->looks.n * sizeof(*v));
        if (!v)
            return;
        k->looks.v = v;
        k->looks.cap = desk->looks.n;
    }
    memcpy(k->looks.v, desk->looks.v, desk->looks.n * sizeof(*k->looks.v));
    k->looks.n = desk->looks.n;
    k->pose = ba_pose_of(s);
    k->posed = true;
}

static struct ba_dvec corner(const struct ba_item *it)
{
    double x = it->shape->box.x0, y = it->shape->box.y0;
    return (struct ba_dvec) {it->fill[0][0] * x + it->fill[0][2], it->fill[1][1] * y + it->fill[1][2]};
}

static void place_sheet(struct ba_desk *desk, struct ba_sheet *sheet)
{
    struct ba_sprite *sp = &desk->sprites.v[desk->sprites.n - 1];
    sp->sheet = sheet;
    if (sp->n < 3)
        return;
    const struct ba_draw *d = &desk->draws.v[sp->first];
    const struct ba_item *it[3];
    for (int i = 0; i < 3; i++)
        it[i] = &desk->items.v[d[i].first];
    const struct ba_rect *box = &it[0]->shape->box;
    struct ba_dvec at = corner(it[0]);
    sp->sheet_x = at.x;
    sp->sheet_y = at.y;
    sp->cell_w = it[0]->fill[0][0] * (box->x1 - box->x0);
    sp->cell_h = it[0]->fill[1][1] * (box->y1 - box->y0);
    double step = corner(it[2]).y - at.y;
    if (fabs(step - sp->cell_h) > 0.2 * sp->cell_h + 0.125)
        sp->cell_h = step;
}

// Whether the line is over before this renderer's next frame, going by the last step:
// signs drawn frame by frame have hundreds of those, and what is kept is never used.
static bool is_last(const ASS_Renderer *r, const ASS_Event *e)
{
    return r->step > 0 && e->Start + e->Duration <= r->now + r->step * 3 / 4;
}

static bool draw_event(struct ba_desk *desk, ASS_Event *e)
{
    ASS_Renderer *r = desk->r;
    struct ba_kept *k = kept_of(r, e);
    if (k && k->live && in_reach(r, k) && r->now >= k->from && r->now < k->until &&
        reuse(desk, k))
        return true;
    struct ba_sheet *sheet = ba_sheet_of(e);
    const char *text = e->Text;
    if (sheet) {
        if (!ba_sheet_pin(sheet)) {
            text = sheet->text;
            sheet = NULL;
        }
        ba_sheet_unpin(ba_sheet_of(e));
        if (!text)
            return false;
    }
    struct ba_program **slot = k && k->prog ? k->prog : program_of(r, text);
    if (k)
        k->prog = slot;
    const struct ba_program *prog = slot ? *slot : NULL;
    struct ba_eval state;
    if (!prog || !ba_eval_event(&state, desk, e, prog))
        return false;
    if (k && recolor(desk, k, &state))
        return true;
    if (!ba_layout_event(&state))
        return false;
    if (sheet)
        place_sheet(desk, sheet);
    if (k && is_last(r, e))
        k->live = k->posed = false;
    else if (k)
        keep(desk, k, &state);
    return true;
}

static int cmp_pending(const void *a, const void *b)
{
    const struct ba_pending *x = a, *y = b;
    if (x->layer != y->layer)
        return x->layer < y->layer ? -1 : 1;
    if (x->order != y->order)
        return x->order < y->order ? -1 : 1;
    return x->event - y->event;
}

static void draw_batch(void *ctx, int batch, int worker)
{
    ASS_Renderer *r = ctx;
    struct ba_desk *desk = &r->desks[worker];
    int end = (batch + 1) * BATCH < r->pending.n ? (batch + 1) * BATCH : r->pending.n;
    for (int i = batch * BATCH; i < end; i++) {
        struct ba_pending *p = &r->pending.v[i];
        p->desk = worker;
        p->sprite = draw_event(desk, &r->track->events[p->event]) ? desk->sprites.n - 1 : -1;
    }
}

static void gather_sprite(ASS_Renderer *r, const struct ba_pending *p)
{
    const struct ba_desk *desk = &r->desks[p->desk];
    if (p->sprite < 0)
        return;
    struct ba_sprite *sp = ba_push(&r->sprites);
    if (!sp)
        return;
    *sp = desk->sprites.v[p->sprite];
    sp->event = &r->track->events[p->event];
    int from = sp->first;
    sp->first = r->draws.n;
    if (!ba_vec_reserve(&r->draws, r->draws.n + sp->n, sizeof(*r->draws.v))) {
        r->sprites.n--;
        return;
    }
    for (int i = 0; i < sp->n; i++) {
        struct ba_draw *d = &r->draws.v[r->draws.n++];
        *d = desk->draws.v[from + i];
        d->items = desk->items.v + d->first;
        int *job = d->fresh ? ba_push(&r->mask_jobs) : NULL;
        if (job)
            *job = d - r->draws.v;
        job = d->fresh_rim ? ba_push(&r->rim_jobs) : NULL;
        if (job)
            *job = d - r->draws.v;
    }
}

#define GATHER(vec) \
    if (ba_vec_reserve(&r->vec, r->vec.n + desk->vec.n, sizeof(*r->vec.v)) && desk->vec.n) { \
        memcpy(r->vec.v + r->vec.n, desk->vec.v, desk->vec.n * sizeof(*r->vec.v)); \
        r->vec.n += desk->vec.n; \
    }

static void gather_jobs(ASS_Renderer *r)
{
    for (int i = 0; i < r->n_desks; i++) {
        const struct ba_desk *desk = &r->desks[i];
        GATHER(stroke_jobs)
        GATHER(lod_jobs)
        GATHER(letter_jobs)
        GATHER(glow_jobs)
    }
}

static void clear_desks(ASS_Renderer *r, bool ahead)
{
    for (int i = 0; i < r->n_desks; i++) {
        struct ba_desk *desk = &r->desks[i];
        desk->ahead = ahead;
        desk->items.n = desk->draws.n = desk->sprites.n = 0;
        desk->stroke_jobs.n = desk->lod_jobs.n = desk->letter_jobs.n = desk->glow_jobs.n = 0;
    }
}

static void prepare_event(void *ctx, int i, int worker)
{
    ASS_Renderer *r = ctx;
    double now = ba_clock_ms();
    if (now > r->ahead_until || (i >= r->ahead_share && now > r->idle_until))
        return;
    __atomic_add_fetch(&r->ahead_done, 1, __ATOMIC_RELAXED);
    ASS_Event *e = &r->track->events[r->track->parser_priv->index.order[r->ahead_at + i]];
    if (!e->Text || e->Style < 0 || e->Style >= r->track->n_styles || ba_sheet_of(e))
        return;
    struct ba_kept *k = kept_of(r, e);
    struct ba_program **slot = k && k->prog ? k->prog : program_of(r, e->Text);
    if (k)
        k->prog = slot;
    struct ba_eval state;
    if (slot && *slot && ba_eval_event(&state, &r->desks[worker], e, *slot))
        ba_layout_event(&state);
}

static void prepare_ahead(ASS_Renderer *r, double began)
{
    const struct ba_index *x = r->stateless ? NULL : ba_index_of(r->track);
    if (!x)
        return;
    int from = ba_index_started(x, r->track, r->now);
    int to = ba_index_started(x, r->track, r->now + AHEAD_MS);
    if (r->ahead_for != x->generation)
        r->ahead_at = 0;
    r->ahead_for = x->generation;
    if (r->ahead_at < from || r->ahead_at > to)
        r->ahead_at = from;
    double step = r->frame_ms, now = ba_clock_ms();
    double spent = now - began, room = FRAME_SHARE * step - spent, most = AHEAD_SHARE * step;
    // right after a start nothing is known yet, and that frame is the slowest anyway
    if (!r->usual_ms)
        r->usual_ms = spent < LIGHT_SHARE * step ? spent : LIGHT_SHARE * step;
    bool heavy = spent > HEAVY * r->usual_ms && spent > LIGHT_SHARE * step;
    r->usual_ms += (spent - r->usual_ms) / 16;
    if (r->ahead_at == to || room <= 0 || heavy)
        return;
    int share = ceil((to - r->ahead_at) * 2 * step / AHEAD_MS);
    int due = ba_index_started(x, r->track, r->now + SOON * step) - r->ahead_at;
    share = share < due ? due : share;
    share = share < LEAST_AHEAD ? LEAST_AHEAD : share;
    r->ahead_share = share;
    r->idle_until = now + IDLE_SHARE * step;
    r->ahead_until = now + (room < most ? room : most);
    r->ahead_done = 0;
    clear_desks(r, true);
    ba_pool_run(r->pool, prepare_event, r, to - r->ahead_at);
    r->ahead_at += r->ahead_done;
    gather_jobs(r);
    ba_run_shape_jobs(r);
}

static void line_up(ASS_Renderer *r)
{
    r->pending.n = 0;
    if (!ba_vec_reserve(&r->pending, r->active.n, sizeof(*r->pending.v)))
        return;
    bool sorted = true;
    for (int i = 0; i < r->active.n; i++) {
        int event = r->active.v[i];
        const ASS_Event *e = &r->track->events[event];
        if (!e->Text || e->Style < 0 || e->Style >= r->track->n_styles)
            continue;
        struct ba_pending *p = &r->pending.v[r->pending.n++];
        *p = (struct ba_pending) {e->Layer, e->ReadOrder, event, 0, -1};
        sorted &= r->pending.n == 1 || cmp_pending(p - 1, p) < 0;
    }
    if (!sorted)
        qsort(r->pending.v, r->pending.n, sizeof(*r->pending.v), cmp_pending);
}

static void lay_out_frame(ASS_Renderer *r)
{
    check_kept(r);
    find_overlapping(r, r->now);
    line_up(r);
    clear_desks(r, false);
    ba_pool_run(r->pool, draw_batch, r, (r->pending.n + BATCH - 1) / BATCH);
    for (int i = 0; i < r->pending.n; i++)
        gather_sprite(r, &r->pending.v[i]);
    ba_fit_masks(r);
    gather_jobs(r);
}

static struct render_priv *slot_of(ASS_Renderer *r, ASS_Event *event)
{
    struct render_priv *slot;
    if (r->stateless) {
        int n = r->track->n_events, had = r->slots.n;
        if (had < n) {
            if (!ba_vec_reserve(&r->slots, n, sizeof(*r->slots.v)))
                return NULL;
            memset(r->slots.v + had, 0, (n - had) * sizeof(*r->slots.v));
            r->slots.n = n;
        }
        slot = &r->slots.v[event - r->track->events];
    } else {
        if (!event->render_priv)
            event->render_priv = calloc(1, sizeof(*event->render_priv));
        slot = event->render_priv;
    }
    if (slot && slot->round != r->round)
        *slot = (struct render_priv) {.round = r->round, .sheet = slot->sheet};
    return slot;
}

static bool shown_at(const ASS_Event *e, long long now)
{
    return e->Start <= now && now < e->Start + e->Duration;
}

static void use_given(ASS_Renderer *r)
{
    for (int i = 0; i < r->given.n; i++) {
        const ASS_Placement *p = &r->given.v[i];
        if (p->event < 0 || p->event >= r->track->n_events ||
            !shown_at(&r->track->events[p->event], r->now))
            continue;
        struct render_priv *slot = slot_of(r, &r->track->events[p->event]);
        if (!slot)
            continue;
        slot->top = p->top;
        slot->height = p->height;
        slot->left = p->left;
        slot->width = p->width;
    }
    r->given.n = 0;
}

int ass_get_placements(ASS_Renderer *r, ASS_Placement *list, int size)
{
    int n = 0;
    for (int i = 0; r->stateless && i < r->sprites.n; i++) {
        const struct ba_sprite *sp = &r->sprites.v[i];
        if (!sp->collides || !shown_at(sp->event, r->now))
            continue;
        int event = sp->event - r->track->events;
        const struct render_priv *slot = event < r->slots.n ? &r->slots.v[event] : NULL;
        if (!slot || slot->round != r->round || slot->height <= 0)
            continue;
        if (list && n < size)
            list[n] = (ASS_Placement) {event, slot->top, slot->height, slot->left, slot->width};
        n++;
    }
    return n;
}

int ass_set_placements(ASS_Renderer *r, const ASS_Placement *list, int n)
{
    r->given.n = 0;
    if (n <= 0)
        return 0;
    if (!ba_vec_reserve(&r->given, n, sizeof(*list)))
        return -1;
    memcpy(r->given.v, list, n * sizeof(*list));
    r->given.n = n;
    return 0;
}

static bool shares_history(ASS_Renderer *r, const ASS_Event *event)
{
    if (!r->stateless)
        return true;
    find_overlapping(r, event->Start);
    for (int i = 0; i < r->active.n; i++) {
        const ASS_Event *other = &r->track->events[r->active.v[i]];
        if (other != event && other->Layer == event->Layer && !positioned(r, other))
            return true;
    }
    return false;
}

static bool crosses(const struct ba_rect *a, const struct ba_rect *b)
{
    return a->y0 < b->y1 && b->y0 < a->y1 && a->x0 < b->x1 && b->x0 < a->x1;
}

static void keep_sorted(struct ba_rect *used, int *n, struct ba_rect s)
{
    int i = (*n)++;
    for (; i > 0 && used[i - 1].y0 > s.y0; i--)
        used[i] = used[i - 1];
    used[i] = s;
}

static struct ba_rect sprite_rect(int top, int height, int left, int width)
{
    return (struct ba_rect) {.x0 = left, .y0 = top, .x1 = left + width, .y1 = top + height};
}

static void move_sprite(struct ba_sprite *sp, int shift)
{
    sp->shift += shift;
    sp->top += shift;
}

static int free_shift(const struct ba_rect *used, int n, struct ba_rect s, int dir)
{
    int shift = 0;
    for (int k = 0; k < n; k++) {
        const struct ba_rect *u = &used[dir == 1 ? k : n - 1 - k];
        if (s.y1 + shift <= u->y0 || s.y0 + shift >= u->y1 || s.x1 <= u->x0 || s.x0 >= u->x1)
            continue;
        shift = dir == 1 ? u->y1 - s.y0 : u->y0 - s.y1;
    }
    return shift;
}

static void separate(ASS_Renderer *r, struct ba_sprite *sp, int n)
{
    struct ba_rect *used = malloc(n * sizeof(*used));
    int n_used = 0;
    if (!used)
        return;
    for (int i = 0; i < n; i++) {
        if (!sp[i].collides || !sp[i].height || !sp[i].width)
            continue;
        if (!r->history_dependent)
            r->history_dependent = shares_history(r, sp[i].event);
        struct render_priv *slot = slot_of(r, sp[i].event);
        if (!slot || slot->height <= 0)
            continue;
        struct ba_rect s = sprite_rect(slot->top, slot->height, slot->left, slot->width);
        bool keep = slot->height == sp[i].height;
        for (int k = 0; keep && k < n_used; k++)
            keep = !crosses(&s, &used[k]);
        if (!keep) {
            slot->top = slot->height = slot->left = slot->width = 0;
            continue;
        }
        keep_sorted(used, &n_used, s);
        move_sprite(&sp[i], slot->top - sp[i].top);
    }
    for (int i = 0; i < n; i++) {
        if (!sp[i].collides || !sp[i].height || !sp[i].width)
            continue;
        struct render_priv *slot = slot_of(r, sp[i].event);
        if (!slot || slot->height)
            continue;
        struct ba_rect s = sprite_rect(sp[i].top, sp[i].height, sp[i].left, sp[i].width);
        int shift = free_shift(used, n_used, s, sp[i].dir);
        move_sprite(&sp[i], shift);
        s.y0 += shift;
        s.y1 += shift;
        keep_sorted(used, &n_used, s);
        slot->top = sp[i].top;
        slot->height = sp[i].height;
        slot->left = sp[i].left;
        slot->width = sp[i].width;
    }
    free(used);
}

static void fix_collisions(ASS_Renderer *r)
{
    for (int i = 0, end; i < r->sprites.n; i = end) {
        int layer = r->sprites.v[i].event->Layer;
        for (end = i + 1; end < r->sprites.n; end++) {
            if (r->sprites.v[end].event->Layer != layer)
                break;
        }
        separate(r, &r->sprites.v[i], end - i);
    }
}

// Sorts images of several renders of one track the way ass_render_frame() orders them.
static uint64_t image_key(const ASS_Event *e, int type)
{
    long long layer = (long long) e->Layer + 32768;
    layer = layer < 0 ? 0 : layer > 0xffff ? 0xffff : layer;
    int part = type == IMAGE_TYPE_SHADOW ? 0 : type == IMAGE_TYPE_OUTLINE ? 1 : 2;
    return (uint64_t) layer << 48 | (uint64_t) ((unsigned) e->ReadOrder ^ 0x80000000u) << 16 |
           part << 14;
}

// Also where this frame has it already.
static void fill_small(ASS_Renderer *r, const struct ba_bitmap *b)
{
    ba_bitmap_fill(b);
    for (int i = 0; i < r->images[r->cur_images].n; i++) {
        struct ba_image *img = &r->images[r->cur_images].v[i];
        if (img->of != b)
            continue;
        img->by = 0;
        img->flat = b->flat;
        img->flat_cols = b->flat_cols;
        img->img.stride = b->stride;
        img->img.bitmap = b->px ? b->px + (size_t) img->y * b->stride + img->x : NULL;
    }
}

static void push_image(ASS_Renderer *r, const struct ba_sprite *sp, const struct ba_bitmap *b,
                 struct ba_rect at, uint32_t color, int type, int ox, int oy)
{
    int y0 = at.y0 + sp->shift, y1 = at.y1 + sp->shift;
    if (sp->shift) {
        y0 = y0 < 0 ? 0 : y0;
        y1 = y1 > r->height ? r->height : y1;
    }
    if (y0 >= y1)
        return;
    struct ba_image *img = ba_push(&r->images[r->cur_images]);
    if (!img)
        return;
    if (b->by && ((at.x0 > ox && at.x0 > 0) || (at.x1 < ox + b->w && at.x1 < r->width) ||
                  (at.y0 > oy && y0 > 0) || (at.y1 < oy + b->h && y1 < r->height)))
        fill_small(r, b);       // cut off where one can see it
    size_t row = y0 - sp->shift - oy;
    if (r->want_scene) {
        struct ba_mark *mark = ba_push(&r->marks[r->cur_images]);
        if (!mark) {
            r->images[r->cur_images].n--;
            return;
        }
        *mark = (struct ba_mark) {b->sketch, b->part, at.x0 - ox, row};
    }
    *img = (struct ba_image) {
        .id = b->serial * UINT64_C(0x9e3779b97f4a7c15) + row * b->stride + (at.x0 - ox),
        .key = image_key(sp->event, type),
        .flat = b->flat, .flat_cols = b->flat_cols, .x = at.x0 - ox, .y = row,
        .of = b, .by = b->by, .w = b->w, .h = b->h,
    };
    img->img = (ASS_Image) {
        .w = at.x1 - at.x0, .h = y1 - y0, .stride = b->stride,
        .bitmap = b->px ? b->px + (b->by ? 0 : row * b->stride + (at.x0 - ox)) : NULL,
        .color = color, .dst_x = at.x0, .dst_y = y0, .type = type,
    };
}

static void emit(ASS_Renderer *r, const struct ba_sprite *sp, const struct ba_bitmap *b,
                 struct ba_rect at, uint32_t color, int type, int ox, int oy)
{
    if ((color & 0xff) == 0xff || at.x0 >= at.x1)
        return;
    const struct ba_part *p = r->want_scene && b->sketch ? &b->sketch->parts[b->part] : NULL;
    if (!p || !p->cuts) {
        push_image(r, sp, b, at, color, type, ox, oy);
        return;
    }
    struct ba_bitmap solid = *b;
    solid.sketch = NULL;
    solid.part = 0;
    for (int i = 0; i < p->n_cuts; i++) {
        const struct ba_cut *c = &p->cuts[i];
        struct ba_rect k = {.x0 = ox + c->x0, .y0 = oy + c->y0, .x1 = ox + c->x1, .y1 = oy + c->y1};
        k = meet(k, at);
        if (k.x0 < k.x1 && k.y0 < k.y1)
            push_image(r, sp, c->solid ? &solid : b, k, color, type, ox, oy);
    }
}

static void emit_split(ASS_Renderer *r, const struct ba_sprite *sp, const struct ba_bitmap *b,
                       struct ba_rect at, const uint32_t c[2], int brk, int type, int ox, int oy)
{
    struct ba_rect left = at, right = at;
    if (left.x1 > brk)
        left.x1 = brk;
    if (right.x0 < brk)
        right.x0 = brk;
    emit(r, sp, b, left, c[0], type, ox, oy);
    emit(r, sp, b, right, c[1], type, ox, oy);
}

static void draw_bitmap(ASS_Renderer *r, const struct ba_sprite *sp, const struct ba_bitmap *b,
                        int dx, int dy, const uint32_t c[2], int brk, int type)
{
    if (ba_bitmap_empty(b))
        return;
    int x = b->x + dx, y = b->y + dy;
    struct ba_rect all = {.x0 = x, .y0 = y, .x1 = x + b->w, .y1 = y + b->h};
    struct ba_rect k = sp->clip;
    if (!sp->clip_inverse) {
        emit_split(r, sp, b, meet(all, k), c, brk, type, x, y);
        return;
    }
    struct ba_rect see = {
        .x0 = r->set.left, .y0 = r->set.top,
        .x1 = r->set.left + r->content_w, .y1 = r->set.top + r->content_h,
    };
    all = meet(all, see);
    if (all.x0 >= all.x1)
        return;
    struct ba_rect hole = meet(all, k);
    if (hole.x0 >= hole.x1) {
        emit_split(r, sp, b, all, c, brk, type, x, y);
        return;
    }
    struct ba_rect parts[4] = {all, all, all, all};
    parts[0].x1 = hole.x0;
    parts[1].x0 = parts[2].x0 = hole.x0;
    parts[1].x1 = parts[2].x1 = hole.x1;
    parts[1].y1 = hole.y0;
    parts[2].y0 = hole.y1;
    parts[3].x0 = hole.x1;
    for (int i = 0; i < 4; i++)
        emit_split(r, sp, b, parts[i], c, brk, type, x, y);
}

enum layer { SHADOW, BORDER, FILL };

struct surface {
    const struct ba_bitmap *b;
    int dx, dy, id;
};

static struct surface surface_of(const struct ba_draw *d, enum layer layer)
{
    const struct ba_mask *m = d->mask;
    struct surface s = {.dx = d->x, .dy = d->y};
    if (layer == SHADOW) {
        if (!(d->filter.flags & MASK_SHADOW) || (d->c[3] & 0xff) == 0xff)
            return s;
        s.b = m->shadow_is_border ? &m->border : m->shadow_is_fill ? &m->fill : &m->shadow;
        s.id = m->shadow_is_border ? BORDER : m->shadow_is_fill ? FILL : SHADOW;
        s.dx += m->shadow_dx;
        s.dy += m->shadow_dy;
    } else if (layer == BORDER) {
        if (!(d->filter.flags & MASK_BORDER) || (d->c[2] & 0xff) == 0xff ||
            (d->effect == FX_KO && !d->brk))
            return s;
        s.b = &m->border;
        s.id = BORDER;
    } else {
        s.b = &m->fill;
        s.id = FILL;
        if (!d->effect && (d->c[0] & 0xff) == 0xff)
            s.b = NULL;
    }
    if (s.b && ba_bitmap_empty(s.b))
        s.b = NULL;
    return s;
}

static struct ba_clipped *clip_surface(ASS_Renderer *r, const struct ba_sprite *sp,
                                       const struct ba_draw *d, const struct surface *s)
{
    return ba_clip_bitmap(r, s->b, (uint64_t) d->mask->id << 2 | s->id, sp->vclip,
                          s->dx, s->dy, sp->vclip_inverse, !ba_only_vclip(r, sp, d));
}

static void need_clip(ASS_Renderer *r, struct ba_clip_mask *m, const struct surface *s)
{
    struct ba_rect at = {s->b->x + s->dx, s->b->y + s->dy, 0, 0};
    at.x1 = at.x0 + s->b->w;
    at.y1 = at.y0 + s->b->h;
    struct ba_rect *crop = &m->crop, screen = {0, 0, r->width, r->height};
    at = meet(at, screen);
    if (at.x0 >= at.x1 || at.y0 >= at.y1 || covers(crop, &at))
        return;
    if (crop->x0 < crop->x1) {
        at = (struct ba_rect) {
            (at.x0 < crop->x0 ? at.x0 : crop->x0) - CLIP_ROOM,
            (at.y0 < crop->y0 ? at.y0 : crop->y0) - CLIP_ROOM,
            (at.x1 > crop->x1 ? at.x1 : crop->x1) + CLIP_ROOM,
            (at.y1 > crop->y1 ? at.y1 : crop->y1) + CLIP_ROOM,
        };
        at = meet(at, screen);
    }
    *crop = at;
    struct ba_clip_mask **job = m->queued ? NULL : ba_push(&r->clip_jobs);
    if (job) {
        *job = m;
        m->queued = true;
    }
}

static void cut_surfaces(ASS_Renderer *r, bool ready)
{
    for (int i = 0; i < r->sprites.n; i++) {
        const struct ba_sprite *sp = &r->sprites.v[i];
        for (int k = 0; sp->vclip && k < 3 * sp->n; k++) {
            const struct ba_draw *d = &r->draws.v[sp->first + k / 3];
            struct surface s = {0};
            if (d->mask)
                s = surface_of(d, k % 3);
            if (s.b && ready)
                clip_surface(r, sp, d, &s);
            else if (s.b)
                need_clip(r, sp->vclip, &s);
        }
    }
}

static void prepare_clips(ASS_Renderer *r)
{
    cut_surfaces(r, false);
    ba_run_clip_masks(r);
    cut_surfaces(r, true);
    ba_run_clips(r);
}

static void draw_layer(ASS_Renderer *r, const struct ba_sprite *sp, enum layer layer)
{
    static const int types[] = {IMAGE_TYPE_SHADOW, IMAGE_TYPE_OUTLINE, IMAGE_TYPE_CHARACTER};
    for (int i = 0; i < sp->n; i++) {
        const struct ba_draw *d = &r->draws.v[sp->first + i];
        if (!d->mask)
            continue;
        struct surface s = surface_of(d, layer);
        if (!s.b)
            continue;
        uint32_t c[2] = {d->c[3], d->c[3]};
        int brk = INT_MAX;
        if (layer == BORDER)
            c[0] = c[1] = d->c[2];
        if (layer == FILL) {
            c[0] = d->c[0];
            c[1] = d->c[1];
            if (d->effect == FX_KF)
                brk = d->brk;
            else if (d->effect && !d->brk)
                brk = INT_MIN;
        }
        if (sp->vclip) {
            const struct ba_clipped *clip = clip_surface(r, sp, d, &s);
            if (!clip || !clip->ready)
                continue;
            draw_bitmap(r, sp, &clip->cut, s.dx, s.dy, c, brk, types[layer]);
            s.b = &clip->b;
        }
        draw_bitmap(r, sp, s.b, s.dx, s.dy, c, brk, types[layer]);
    }
}

static int clamp_to(int v, int hi)
{
    return v < 0 ? 0 : v > hi ? hi : v;
}

static bool make_solid(ASS_Renderer *r)
{
    size_t need = (size_t) r->width * r->height;
    if (r->solid_size >= need)
        return true;
    free(r->solid);
    r->solid = malloc(need);
    r->solid_size = r->solid ? need : 0;
    if (!r->solid)
        return false;
    memset(r->solid, 0xff, need);
    r->forget = true;
    return true;
}

static void draw_cells(ASS_Renderer *r, const struct ba_sprite *sp, const struct ba_rect *at)
{
    const struct ba_mosaic *m = &sp->sheet->m;
    int x0 = clamp_to(at->x0, r->width), x1 = clamp_to(at->x1, r->width);
    int y0 = clamp_to(at->y0, r->height), y1 = clamp_to(at->y1, r->height);
    double kx = (double) m->cols / (at->x1 - at->x0), ky = (double) m->rows / (at->y1 - at->y0);
    struct ba_bitmap b = {.px = r->solid, .serial = 1, .stride = r->width};
    for (int y = y0; y < y1; y++) {
        const uint32_t *row = m->px + (size_t) ((y - at->y0 + 0.5) * ky) * m->cols;
        for (int x = x0, end; x < x1; x = end) {
            uint32_t c = row[(int) ((x - at->x0 + 0.5) * kx)];
            for (end = x + 1; end < x1 && row[(int) ((end - at->x0 + 0.5) * kx)] == c; end++)
                continue;
            emit(r, sp, &b, (struct ba_rect) {x, y, end, y + 1}, c << 8 | (c >> 24 ^ 0xff),
                 IMAGE_TYPE_CHARACTER, x, y);
        }
    }
}

static void draw_sheet(ASS_Renderer *r, const struct ba_sprite *sp)
{
    const struct ba_mosaic *m = &sp->sheet->m;
    struct ba_rect at = {lround(sp->sheet_x), lround(sp->sheet_y),
                         lround(sp->sheet_x + sp->cell_w * m->cols),
                         lround(sp->sheet_y + sp->cell_h * m->rows)};
    if (at.x0 >= at.x1 || at.y0 >= at.y1 || !ba_sheet_pin(sp->sheet))
        return;
    bool alone = r->want_pictures && !r->images[r->cur_images].n;
    struct ba_picture *p = alone ? ba_push(&r->pictures[r->cur_images]) : NULL;
    if (!p) {
        if (make_solid(r))
            draw_cells(r, sp, &at);
        ba_sheet_unpin(sp->sheet);
        return;
    }
    *p = (struct ba_picture) {
        .sheet = sp->sheet,
        .pic = {
            .w = m->cols, .h = m->rows, .stride = m->cols, .pixels = m->px,
            .dst_x = at.x0, .dst_y = at.y0, .dst_w = at.x1 - at.x0, .dst_h = at.y1 - at.y0,
        },
    };
}

static void drop_pictures(ASS_Renderer *r, int list)
{
    for (int i = 0; i < r->pictures[list].n; i++)
        ba_sheet_unpin(r->pictures[list].v[i].sheet);
    r->pictures[list].n = 0;
}

static bool same_pictures(const ASS_Renderer *r)
{
    const struct ba_picture *a = r->pictures[0].v, *b = r->pictures[1].v;
    int n = r->pictures[0].n;
    if (n != r->pictures[1].n)
        return false;
    for (int i = 0; i < n; i++) {
        if (a[i].sheet != b[i].sheet || a[i].pic.pixels != b[i].pic.pixels ||
            memcmp(&a[i].pic.dst_x, &b[i].pic.dst_x, 4 * sizeof(int)))
            return false;
    }
    return true;
}

static void draw_background(ASS_Renderer *r, const struct ba_sprite *sp)
{
    int top = sp->top - sp->shift;
    struct ba_rect at = {
        .x0 = clamp_to(sp->left - sp->back_x, r->width),
        .y0 = clamp_to(top - sp->back_y, r->height),
        .x1 = clamp_to(sp->left + sp->width + sp->back_x, r->width),
        .y1 = clamp_to(top + sp->height + sp->back_y, r->height),
    };
    if (!make_solid(r))
        return;
    struct ba_bitmap b = {.px = r->solid, .serial = 1, .stride = r->width};
    emit(r, sp, &b, at, sp->back_color, IMAGE_TYPE_SHADOW, at.x0, at.y0);
}

static ASS_Scene *make_scene(const ASS_Renderer *r)
{
    int n = r->images[r->cur_images].n;
    ASS_Scene *scene = calloc(1, sizeof(*scene));
    if (!scene)
        return NULL;
    scene->refs = 1;
    scene->parts = malloc((n + 1) * sizeof(*scene->parts));
    scene->sketches = malloc((n + 1) * sizeof(*scene->sketches));
    if (!scene->parts || !scene->sketches) {
        ass_scene_unref(scene);
        return NULL;
    }
    for (int i = 0; i < n; i++) {
        const ASS_Image *img = &r->images[r->cur_images].v[i].img;
        const struct ba_mark *mark = &r->marks[r->cur_images].v[i];
        scene->parts[i] = (ASS_ScenePart) {
            .src_x = mark->x, .src_y = mark->y, .dst_x = img->dst_x, .dst_y = img->dst_y,
            .w = img->w, .h = img->h, .color = img->color, .part = mark->part,
        };
        scene->sketches[i] = mark->sketch ? ba_sketch_ref(mark->sketch) : NULL;
    }
    scene->n = n;
    return scene;
}

static int compare_frames(const ASS_Renderer *r)
{
    const struct ba_image *was = r->images[!r->cur_images].v, *is = r->images[r->cur_images].v;
    int n = r->images[r->cur_images].n, diff = 0;
    if (r->forget || n != r->images[!r->cur_images].n || !same_pictures(r))
        return 2;
    for (int i = 0; i < n; i++) {
        const ASS_Image *a = &was[i].img, *b = &is[i].img;
        if (a->w != b->w || a->h != b->h || a->stride != b->stride ||
            a->color != b->color || a->bitmap != b->bitmap)
            return 2;
        const struct ba_mark *m = r->marks[0].v + i, *o = r->marks[1].v + i;
        if (r->want_scene && (m->sketch != o->sketch || m->part != o->part ||
                              m->x != o->x || m->y != o->y))
            return 2;
        if (a->dst_x != b->dst_x || a->dst_y != b->dst_y)
            diff = 1;
    }
    return diff;
}

struct sweep {
    ASS_Renderer *r;
    uint32_t age;
    size_t freed[COUNTED];
};

static void sweep_map(void *ctx, int i, int worker)
{
    (void) worker;
    struct sweep *s = ctx;
    ASS_Renderer *r = s->r;
    struct ba_map *maps[SWEEPS] = {
        &r->masks, &r->rims, &r->clips, &r->clipped, &r->letters, &r->glows,
        &r->shapes, &r->strokes, &r->lods, &r->shaped, &r->programs,
    };
    if (i < COUNTED) {
        s->freed[i] = maps[i] == &r->masks ?
            ba_map_tidy_marked(maps[i], r->frame, s->age, KEEP_BRIEF, KEEP_ONCE, 2) :
            ba_map_tidy_brief(maps[i], r->frame, s->age,
                              maps[i] == &r->letters ? s->age : KEEP_BRIEF, 2);
        return;
    }
    uint32_t limit = maps[i] == &r->programs ? PROGRAM_LIMIT : r->shape_limit, n = maps[i]->n;
    uint32_t age = n > limit ? KEEP_FRAMES : n > limit / 2 ? 8 * KEEP_FRAMES :
                   maps[i] == &r->programs ? FORGET_LINES : FORGET_FRAMES;
    ba_map_tidy_marked(maps[i], r->frame, age, KEEP_BRIEF, age, 16);
}

static void trim_caches(ASS_Renderer *r)
{
    if (r->stale) {
        ba_map_clear(&r->masks);
        ba_map_clear(&r->rims);
        ba_map_clear(&r->letters);
        ba_map_clear(&r->glows);
        ba_map_clear(&r->clips);
        ba_map_clear(&r->clipped);
        ba_map_clear(&r->strokes);
        ba_map_clear(&r->lods);
        ba_map_clear(&r->shapes);
        ba_map_clear(&r->shaped);
        r->mask_bytes = 0;
        r->forget = true;
        r->stale = false;
        r->config++;
    }
    if (r->stale_fonts) {
        ba_map_clear(&r->fonts_by_name);
        ba_map_clear(&r->glyph_ids);
        r->stale_fonts = false;
        r->config++;
    }
    uint32_t age = r->mask_bytes > r->mask_limit / 2 ? KEEP_FRAMES :
                   r->mask_bytes > r->mask_limit / 4 ? 4 * KEEP_FRAMES : 6 * KEEP_FRAMES;
    struct sweep sweep = {r, age};
    ba_pool_run(r->pool, sweep_map, &sweep, SWEEPS);
    for (int i = 0; i < COUNTED; i++)
        r->mask_bytes -= sweep.freed[i];
    if (r->mask_bytes > r->mask_limit) {
        r->mask_bytes = ba_map_trim(&r->masks, r->mask_limit / 2, r->frame);
        r->mask_bytes += ba_map_trim(&r->rims, r->mask_limit / 8, r->frame);
        r->mask_bytes += ba_map_trim(&r->letters, r->mask_limit / 4, r->frame);
        r->mask_bytes += ba_map_trim(&r->glows, r->mask_limit / 8, r->frame);
        r->mask_bytes += ba_map_trim(&r->clips, r->mask_limit / 8, r->frame);
        r->mask_bytes += ba_map_trim(&r->clipped, r->mask_limit / 4, r->frame);
        r->trimmed = r->frame;
    }
    if (r->frame % SPARE_FRAMES == 0)
        ba_spare_tidy();
    tidy_kept(r);
}

static bool grow_maps(ASS_Renderer *r)
{
    struct ba_map *maps[] = {
        &r->shapes, &r->strokes, &r->lods, &r->shaped, &r->masks, &r->rims, &r->clips, &r->clipped,
        &r->fonts_by_name, &r->glyph_ids, &r->programs, &r->letters, &r->glows,
    };
    for (size_t i = 0; i < sizeof(maps) / sizeof(maps[0]); i++) {
        if (!ba_map_grow(maps[i]))
            return false;
    }
    return true;
}

static double pixel_aspect(ASS_Renderer *r)
{
    const ASS_Track *t = r->track;
    bool fixed = t->LayoutResX > 0 && t->LayoutResY > 0;
    if (r->set.par != 0 && !fixed)
        return r->set.par;
    if (!fixed && (!r->set.storage_w || !r->set.storage_h))
        return 1;
    struct ba_vec res = ba_layout_res(r);
    return (double) r->content_w / r->content_h / ((double) res.x / res.y);
}

static bool hire_workers(ASS_Renderer *r)
{
    if (r->pool_threads != r->threads) {
        ba_pool_free(r->pool);
        r->pool = r->threads > 1 ? ba_pool_create(r->threads) : NULL;
        r->pool_threads = r->threads;
    }
    if (r->n_scratch < r->threads) {
        struct ba_scratch *s = realloc(r->scratch, r->threads * sizeof(*s));
        if (!s)
            return false;
        memset(s + r->n_scratch, 0, (r->threads - r->n_scratch) * sizeof(*s));
        r->scratch = s;
        r->n_scratch = r->threads;
    }
    if (r->n_desks < r->threads) {
        struct ba_desk *d = realloc(r->desks, r->threads * sizeof(*d));
        if (!d)
            return false;
        r->desks = d;
        for (; r->n_desks < r->threads; r->n_desks++)
            d[r->n_desks] = (struct ba_desk) {.r = r, .hb = hb_buffer_create()};
    }
    return true;
}

static bool start_frame(ASS_Renderer *r, ASS_Track *track, long long now)
{
    if (r->content_w <= 0 || r->content_h <= 0 || !r->fonts || r->lib != track->library ||
        !track->n_events)
        return false;
    r->track = track;
    if (now > r->now && now - r->now <= 100)
        r->frame_ms += (now - r->now - r->frame_ms) / 4;
    long long step = now - r->now;
    r->step = step > 0 && step < 1000 ? step : 0;
    r->now = now;
    ba_track_defaults(track);
    if (r->lib->n_fonts != r->n_library_fonts) {
        ba_fonts_update(r->fonts);
        r->n_library_fonts = r->lib->n_fonts;
        r->stale_fonts = true;
    }
    if (!hire_workers(r))
        return false;
    r->par = pixel_aspect(r);
    if (r->stateless) {
        r->round++;
        r->history_dependent = false;
        use_given(r);
    }
    return true;
}

ASS_Image *ass_render_frame(ASS_Renderer *r, ASS_Track *track, long long now, int *change)
{
    if (r->idle_half) {
        if (change)
            *change = 0;
        return NULL;
    }
    double began = ba_clock_ms();
    r->cur_images = !r->cur_images;
    r->images[r->cur_images].n = r->marks[r->cur_images].n = 0;
    drop_pictures(r, r->cur_images);
    r->frame++;
    trim_caches(r);
    if (!grow_maps(r) || !start_frame(r, track, now)) {
        if (change)
            *change = 2;
        return NULL;
    }
    r->draws.n = r->sprites.n = 0;
    ba_sheets_seek(track, now);
    lay_out_frame(r);
    fix_collisions(r);
    ba_run_jobs(r);
    prepare_clips(r);
    for (int i = 0; i < r->sprites.n; i++) {
        const struct ba_sprite *sp = &r->sprites.v[i];
        if (sp->background)
            draw_background(r, sp);
        if (sp->sheet) {
            draw_sheet(r, sp);
            continue;
        }
        for (enum layer l = SHADOW; l <= FILL; l++)
            draw_layer(r, sp, l);
    }
    int n = r->images[r->cur_images].n;
    struct ba_image *img = r->images[r->cur_images].v;
    for (int i = 0; i + 1 < n; i++)
        img[i].img.next = &img[i + 1].img;
    int diff = compare_frames(r);
    if (change)
        *change = diff;
    if (r->want_scene && (diff || !r->scene)) {
        ass_scene_unref(r->scene);
        r->scene = make_scene(r);
    }
    r->forget = false;
    prepare_ahead(r, began);
    if (track->parser_priv->prune_delay >= 0)
        ass_prune_events(track, now - track->parser_priv->prune_delay);
    return n ? &img->img : NULL;
}

unsigned long long ass_nv_image_key(const ASS_Image *img)
{
    return img ? ((const struct ba_image *) img)->key : 0;
}

void ass_nv_set_split(ASS_Renderer *r, int pass, int slot)
{
    (void) slot;
    r->idle_half = pass == 2;
}

void ass_nv_set_flat_unwritten(ASS_Renderer *r, int enable)
{
    if ((r->hollow && !enable) || (r->small && enable != ASS_NV_SMALL))
        r->stale = true;
    r->hollow = enable;
    r->small = enable == ASS_NV_SMALL;
}

unsigned long long ass_nv_image_id(const ASS_Image *img)
{
    if (!img || !img->bitmap)
        return 0;
    uint64_t id = ((const struct ba_image *) img)->id;
    return id ? id : 1;
}

const unsigned char *ass_nv_image_flat(const ASS_Image *img, int *cols, int *x, int *y)
{
    const struct ba_image *p = (const struct ba_image *) img;
    if (!p || !img->bitmap || !p->flat)
        return NULL;
    *cols = p->flat_cols;
    *x = p->x;
    *y = p->y;
    return p->flat;
}

int ass_nv_image_small(const ASS_Image *img, int *w, int *h)
{
    const struct ba_image *p = (const struct ba_image *) img;
    *w = p->w;
    *h = p->h;
    return img->bitmap ? p->by : 0;
}

void ass_nv_image_small_copy(const ASS_Image *img, int x, int y, int w, int h,
                             unsigned char *to, int stride)
{
    const struct ba_image *p = (const struct ba_image *) img;
    int have_w = p->w / p->by - 2, have_h = p->h / p->by - 2;
    // with the border, in the pixels there are
    int x0 = x - 2, x1 = x + w, from = x0 > 0 ? x0 : 0, end = x1 < have_w ? x1 : have_w;
    to -= stride + 1;
    for (int i = y - 2; i < y + h; i++, to += stride) {
        if (i < 0 || i >= have_h || from >= end) {
            memset(to, 0, x1 - x0);
            continue;
        }
        memset(to, 0, from - x0);
        memcpy(to + from - x0, img->bitmap + (size_t) i * img->stride + from, end - from);
        memset(to + end - x0, 0, x1 - end);
    }
}

static void reconfigure(ASS_Renderer *r)
{
    const struct ba_settings *s = &r->set;
    r->round++;
    r->stale = true;
    r->width = s->frame_w;
    r->height = s->frame_h;
    r->content_w = s->frame_w - s->left - s->right;
    r->content_h = s->frame_h - s->top - s->bottom;
    long long a = (long long) r->content_w * r->height, b = (long long) r->content_h * r->width;
    r->fit_w = a >= b ? r->width : (double) a / r->content_h;
    r->fit_h = a <= b ? r->height : (double) b / r->content_w;
}

void ass_nv_set_memory(void *(*get)(size_t size), int (*give)(void *ptr, size_t size))
{
    ba_spare_source(get, give);
}

ASS_Renderer *ass_renderer_init(ASS_Library *lib)
{
    ASS_Renderer *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    ba_spare_open();
    ba_sigma_init();
    r->lib = lib;
    r->set.font_scale = 1;
    r->set.overrides = ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE;
    r->set.shaper = ASS_SHAPING_COMPLEX;
    r->shape_limit = SHAPE_LIMIT;
    r->mask_limit = MASK_LIMIT;
    r->frame_ms = 1000 / 24.0;
    int cpus = ba_cpus();
    r->threads = r->pool_threads = 1;
    ass_set_threads(r, cpus < 4 ? cpus : 4);
    ba_mask_maps(r);
    if (FT_Init_FreeType(&r->ft)) {
        ass_renderer_done(r);
        return NULL;
    }
    return r;
}

static void free_desk(struct ba_desk *d)
{
    void *lists[] = {
        d->looks.v, d->cells.v, d->drawings.v, d->glyphs.v, d->lines.v, d->text.v,
        d->levels.v, d->bidi.v, d->order.v, d->breaks.v, d->key.v, d->rim_key.v, d->items.v, d->draws.v,
        d->sprites.v, d->stroke_jobs.v, d->lod_jobs.v, d->letter_jobs.v, d->glow_jobs.v,
    };
    for (size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++)
        free(lists[i]);
    hb_buffer_destroy(d->hb);
}

void ass_renderer_done(ASS_Renderer *r)
{
    if (!r)
        return;
    ba_pool_free(r->pool);
    drop_kept(r);
    ass_scene_unref(r->scene);
    drop_pictures(r, 0);
    drop_pictures(r, 1);
    for (int i = 0; i < r->n_scratch; i++)
        ba_scratch_free(&r->scratch[i]);
    free(r->scratch);
    struct ba_map *maps[] = {
        &r->masks, &r->rims, &r->clips, &r->clipped, &r->strokes, &r->lods, &r->shapes,
        &r->shaped, &r->fonts_by_name, &r->glyph_ids, &r->programs, &r->letters, &r->glows,
    };
    for (size_t i = 0; i < sizeof(maps) / sizeof(maps[0]); i++)
        ba_map_free(maps[i]);
    for (int i = 0; i < r->n_desks; i++)
        free_desk(&r->desks[i]);
    void *lists[] = {
        r->desks, r->pending.v, r->draws.v, r->sprites.v,
        r->stroke_jobs.v, r->lod_jobs.v, r->letter_jobs.v, r->glow_jobs.v, r->mask_jobs.v, r->rim_jobs.v, r->clip_jobs.v, r->cut_jobs.v,
        r->active.v, r->images[0].v, r->images[1].v, r->marks[0].v, r->marks[1].v,
        r->pictures[0].v, r->pictures[1].v, r->slots.v, r->given.v, r->solid,
        r->kept.v, r->user_style.FontName,
    };
    for (size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++)
        free(lists[i]);
    if (r->fonts)
        ba_fonts_free(r->fonts);
    if (r->ft)
        FT_Done_FreeType(r->ft);
    free(r);
    ba_spare_close();
}

#define SET(field, value) do {      \
        if ((field) == (value))     \
            return;                 \
        (field) = (value);          \
        reconfigure(r);             \
    } while (0)

static bool set_size(int *w, int *h, int new_w, int new_h)
{
    if (new_w <= 0 || new_h <= 0 || new_w > INT_MAX / new_h)
        new_w = new_h = 0;
    bool changed = *w != new_w || *h != new_h;
    *w = new_w;
    *h = new_h;
    return changed;
}

void ass_set_frame_size(ASS_Renderer *r, int w, int h)
{
    if (set_size(&r->set.frame_w, &r->set.frame_h, w, h))
        reconfigure(r);
}

void ass_set_storage_size(ASS_Renderer *r, int w, int h)
{
    if (set_size(&r->set.storage_w, &r->set.storage_h, w, h))
        reconfigure(r);
}

void ass_set_shaper(ASS_Renderer *r, ASS_ShapingLevel level)
{
    r->set.shaper = level == ASS_SHAPING_SIMPLE ? level : ASS_SHAPING_COMPLEX;
}

void ass_set_margins(ASS_Renderer *r, int top, int bottom, int left, int right)
{
    struct ba_settings *s = &r->set;
    if (s->top == top && s->bottom == bottom && s->left == left && s->right == right)
        return;
    s->top = top;
    s->bottom = bottom;
    s->left = left;
    s->right = right;
    reconfigure(r);
}

void ass_set_use_margins(ASS_Renderer *r, int use)
{
    r->set.use_margins = use;
}

void ass_set_pixel_aspect(ASS_Renderer *r, double par)
{
    SET(r->set.par, par < 0 ? 0 : par);
}

void ass_set_aspect_ratio(ASS_Renderer *r, double dar, double sar)
{
    ass_set_pixel_aspect(r, dar / sar);
}

void ass_set_font_scale(ASS_Renderer *r, double scale)
{
    SET(r->set.font_scale, scale);
}

void ass_set_hinting(ASS_Renderer *r, ASS_Hinting hinting)
{
    SET(r->set.hinting, hinting);
}

void ass_set_line_spacing(ASS_Renderer *r, double spacing)
{
    r->set.line_spacing = spacing;
}

void ass_set_line_position(ASS_Renderer *r, double position)
{
    SET(r->set.line_position, position);
}

void ass_set_selective_style_override_enabled(ASS_Renderer *r, int bits)
{
    SET(r->set.overrides, bits);
}

void ass_set_selective_style_override(ASS_Renderer *r, ASS_Style *style)
{
    char *name = style->FontName ? strdup(style->FontName) : NULL;
    free(r->user_style.FontName);
    r->user_style = *style;
    r->user_style.FontName = name;
    reconfigure(r);
}

void ass_set_fonts(ASS_Renderer *r, const char *path, const char *family, int provider,
                   const char *config, int update)
{
    (void) update;
    reconfigure(r);
    ba_map_clear(&r->fonts_by_name);
    ba_map_clear(&r->shapes);
    ba_map_clear(&r->shaped);
    if (r->fonts)
        ba_fonts_free(r->fonts);
    r->fonts = ba_fonts_create(r->lib, r->ft, family, path, config, provider);
    hire_workers(r);
    r->n_library_fonts = r->lib->n_fonts;
}

int ass_fonts_update(ASS_Renderer *r)
{
    (void) r;
    return 1;
}

void ass_set_cache_limits(ASS_Renderer *r, int glyphs, int megabytes)
{
    r->shape_limit = glyphs > 0 ? glyphs : SHAPE_LIMIT;
    r->mask_limit = megabytes > 0 ? (size_t) megabytes << 20 : MASK_LIMIT;
}

void ass_set_stateless(ASS_Renderer *r, int stateless)
{
    r->stateless = stateless;
}

int ass_frame_history_dependent(ASS_Renderer *r)
{
    return r->history_dependent;
}

void ass_set_pictures(ASS_Renderer *r, int enable)
{
    r->want_pictures = enable;
}

ASS_Picture *ass_get_pictures(ASS_Renderer *r)
{
    struct ba_picture *p = r->pictures[r->cur_images].v;
    int n = r->pictures[r->cur_images].n;
    for (int i = 0; i + 1 < n; i++)
        p[i].pic.next = &p[i + 1].pic;
    return n ? &p->pic : NULL;
}

void ass_set_scenes(ASS_Renderer *r, int enable)
{
    if (r->want_scene == !!enable)
        return;
    r->want_scene = enable;
    r->stale = true;
    ass_scene_unref(r->scene);
    r->scene = NULL;
}

ASS_Scene *ass_get_scene(ASS_Renderer *r)
{
    return r->scene ? ass_scene_ref(r->scene) : NULL;
}

void ass_set_fast(ASS_Renderer *r, int enable)
{
    if (r->fast == !!enable)
        return;
    r->fast = enable;
    r->stale = true;
}

void ass_set_threads(ASS_Renderer *r, int threads)
{
    r->threads = threads < 1 ? 1 : threads > 64 ? 64 : threads;
}

void ass_get_available_font_providers(ASS_Library *lib, ASS_DefaultFontProvider **out,
                                      size_t *n)
{
    (void) lib;
    static const ASS_DefaultFontProvider list[] = {
        ASS_FONTPROVIDER_NONE, ASS_FONTPROVIDER_AUTODETECT,
#if defined(_WIN32)
        ASS_FONTPROVIDER_DIRECTWRITE,
#elif defined(__APPLE__)
        ASS_FONTPROVIDER_CORETEXT,
#elif defined(__ANDROID__)
        ASS_FONTPROVIDER_ANDROID,
#endif
#ifdef BA_FONTCONFIG
        ASS_FONTPROVIDER_FONTCONFIG,
#endif
    };
    *n = sizeof(list) / sizeof(list[0]);
    *out = malloc(sizeof(list));
    if (*out)
        memcpy(*out, list, sizeof(list));
    else
        *n = SIZE_MAX;
}
