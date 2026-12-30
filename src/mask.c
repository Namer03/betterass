#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "crumb.h"
#include "num.h"
#include "render.h"

#define PROOF 512.0
#define STAMP_LIMIT (48u << 20)
#define MOST_CASTS 64

static void drop_shape(void *v)
{
    ba_outline_free(&((struct ba_shape *) v)->o);
}

static void drop_stroke(void *v)
{
    struct ba_stroke *s = v;
    ba_outline_free(&s->o[0]);
    ba_outline_free(&s->o[1]);
}

static void drop_lod(void *v)
{
    struct ba_lod *l = v;
    ba_path_free(&l->path);
    for (int i = 0; i < BA_STAMPS; i++) {
        if (l->held)
            *l->held -= 2 * (size_t) l->stamps[i].w * l->stamps[i].h;
        ba_stamp_free(&l->stamps[i]);
    }
}

static void drop_block(void *v)
{
    ba_crumb_free(*(void **) v);
}

static void drop_mask(void *v)
{
    struct ba_mask *m = v;
    ba_bitmap_free(&m->fill);
    ba_bitmap_free(&m->border);
    ba_bitmap_free(&m->shadow);
    ba_sketch_unref(m->sketch);
}

static void drop_clip(void *v)
{
    ba_sketch_unref(((struct ba_clip_mask *) v)->b.sketch);
    ba_bitmap_free(&((struct ba_clip_mask *) v)->b);
}

static void drop_clipped(void *v)
{
    struct ba_clipped *c = v;
    ba_sketch_unref(c->b.sketch);
    if (c->whole)
        ba_bitmap_free(&c->b);
    else
        ba_split_free(&c->b, &c->cut);
}

static void drop_rim(void *v)
{
    ba_bitmap_free(&((struct ba_rim *) v)->b);
}

static size_t bytes(const struct ba_bitmap *b)
{
    // the same before and after ba_bitmap_fill()
    return (size_t) (b->by ? (b->w + 63) & ~63 : b->stride) * b->h;
}

static size_t sketch_size(const struct ba_sketch *s)
{
    return s ? s->size : 0;
}

static size_t mask_size(const void *v)
{
    const struct ba_mask *m = v;
    return sizeof(*m) + bytes(&m->fill) + bytes(&m->border) + bytes(&m->shadow) +
           sketch_size(m->sketch);
}

static size_t rim_size(const void *v)
{
    const struct ba_rim *e = v;
    return sizeof(*e) + bytes(&e->b);
}

static void drop_glow(void *v)
{
    ba_field_free(&((struct ba_glow *) v)->f);
}

static size_t glow_size(const void *v)
{
    const struct ba_glow *g = v;
    return sizeof(*g) + (size_t) 2 * g->f.w * g->f.h + bytes(&g->f.shape);
}

static size_t clip_size(const void *v)
{
    const struct ba_bitmap *b = &((const struct ba_clip_mask *) v)->b;
    return sizeof(struct ba_clip_mask) + bytes(b) + sketch_size(b->sketch);
}

static size_t clipped_size(const void *v)
{
    const struct ba_clipped *c = v;
    return sizeof(*c) + (c->whole ? bytes(&c->b) : (c->b.by ? c->b.room : 0) + c->b.flat_room) + bytes(&c->cut) +
           sketch_size(c->b.sketch);
}

void ba_mask_maps(ASS_Renderer *r)
{
    ba_map_init(&r->shapes, sizeof(struct ba_shape), drop_shape, NULL);
    ba_map_init(&r->strokes, sizeof(struct ba_stroke), drop_stroke, NULL);
    ba_map_init(&r->lods, sizeof(struct ba_lod), drop_lod, NULL);
    ba_map_init(&r->glows, sizeof(struct ba_glow), drop_glow, glow_size);
    ba_map_init(&r->letters, sizeof(struct ba_letter), ba_letter_drop, ba_letter_size);
    ba_map_init(&r->shaped, 16, drop_block, NULL);
    ba_map_init(&r->fonts_by_name, 16, NULL, NULL);
    ba_map_init(&r->glyph_ids, 16, NULL, NULL);
    ba_map_init(&r->programs, 16, drop_block, NULL);
    ba_map_init(&r->masks, sizeof(struct ba_mask), drop_mask, mask_size);
    ba_map_init(&r->rims, sizeof(struct ba_rim), drop_rim, rim_size);
    ba_map_init(&r->clips, sizeof(struct ba_clip_mask), drop_clip, clip_size);
    ba_map_init(&r->clipped, sizeof(struct ba_clipped), drop_clipped, clipped_size);
}

static void drop_covered_side(struct ba_scratch *s, struct ba_outline o[2])
{
    struct ba_rect all = {-(1 << 20), -(1 << 20), 1 << 20, 1 << 20};
    struct ba_rect a = ba_outline_cbox(&o[0]), b = ba_outline_cbox(&o[1]);
    double w = fmax((double) a.x1 - a.x0, (double) b.x1 - b.x0);
    double h = fmax((double) a.y1 - a.y0, (double) b.y1 - b.y0);
    double scale = fmin(1.0 / 128, PROOF / fmax(w, h));
    double m[3][3] = {{scale, 0, 0}, {0, scale, 0}, {0, 0, 1}};
    struct ba_bitmap side[2] = {0};
    bool ok = o[0].n_pts && o[1].n_pts;
    for (int k = 0; ok && k < 2; k++) {
        struct ba_path path = {0};
        s->path.n = s->path.n_ends = 0;
        ok = ba_path_simplify(&path, &o[k], scale / 4, false) && ba_path_add(&s->path, &path, m) &&
             ba_raster(s, &side[k], all);
        ba_path_free(&path);
    }
    if (ok && ba_bitmap_within(&side[1], &side[0], 8))
        ba_outline_free(&o[1]);
    else if (ok && ba_bitmap_within(&side[0], &side[1], 8))
        ba_outline_free(&o[0]);
    ba_bitmap_free(&side[0]);
    ba_bitmap_free(&side[1]);
}

static void stroke_job(void *ctx, int i, int worker)
{
    ASS_Renderer *r = ctx;
    struct ba_stroke *s = r->stroke_jobs.v[i];
    int turn = s->src->way ? s->src->way : ba_outline_turn(&s->src->o);
    s->ready = ba_stroke(s->o, &s->src->o, s->sx, s->sy, s->bx, s->by, s->tol, turn);
    if (s->ready && !turn && !s->brief)
        drop_covered_side(&r->scratch[worker], s->o);
}

struct ba_lod *ba_find_lod(struct ba_desk *desk, uint32_t id, int side,
                           const struct ba_outline *src, double scale, bool plain)
{
    ASS_Renderer *r = desk->r;
    struct {
        uint32_t id;
        int side, level;
    } key = {id, side, 0};
    frexp(scale, &key.level);
    bool fresh;
    struct ba_lod *l = ba_map_get(&r->lods, &key, sizeof(key), r->frame, &fresh);
    if (fresh) {
        l->src = src;
        l->plain = plain;
        l->scale = ldexp(1, key.level);
        l->held = &r->stamp_bytes;
        if (plain || src->n_pts >= LONG_LINE)
            ba_map_brief(l);
        ba_map_publish(&r->lods, l);
        struct ba_lod **job = ba_push(&desk->lod_jobs);
        if (job)
            *job = l;
    }
    return l;
}

static void lod_job(void *ctx, int i, int worker)
{
    (void) worker;
    struct ba_lod *l = ((ASS_Renderer *) ctx)->lod_jobs.v[i];
    l->ready = l->plain ? ba_path_lines(&l->path, l->src) :
                          ba_path_simplify(&l->path, l->src, l->scale, l->quick);
    ba_path_bounds(&l->path, l->box);
}

static void shift(double out[3][3], const double m[3][3], int x, int y)
{
    for (int j = 0; j < 3; j++) {
        out[0][j] = m[0][j] - m[2][j] * x;
        out[1][j] = m[1][j] - m[2][j] * y;
        out[2][j] = m[2][j];
    }
}

static void add_lod(struct ba_path *out, const struct ba_lod *l, const double m[3][3], int x, int y)
{
    if (!l || !l->ready)
        return;
    double at[3][3];
    shift(at, m, x, y);
    ba_path_add(out, &l->path, at);
}

static const struct ba_stamp *find_stamp(struct ba_scratch *s, struct ba_lod *l, double scale)
{
    int level = scale > 0 ? (int) ceil(log2(scale / l->scale)) : -1;
    if (level < 0 || level >= BA_STAMPS)
        return NULL;
    struct ba_stamp *t = &l->stamps[level];
    int state = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    if (state == STAMP_READY)
        return t;
    if (state || __atomic_add_fetch(&l->uses, 1, __ATOMIC_RELAXED) < 3 ||
        __atomic_load_n(l->held, __ATOMIC_RELAXED) > STAMP_LIMIT ||
        !__atomic_compare_exchange_n(&t->state, &state, STAMP_BUSY, false, __ATOMIC_RELAXED,
                                     __ATOMIC_RELAXED))
        return NULL;
    if (!ba_stamp_make(s, t, &l->path, l->box, ldexp(l->scale, level)))
        return NULL;
    __atomic_add_fetch(l->held, 2 * (size_t) t->w * t->h, __ATOMIC_RELAXED);
    __atomic_store_n(&t->state, STAMP_READY, __ATOMIC_RELEASE);
    return t;
}

static bool aim(struct ba_scratch *s, struct ba_cast *c, struct ba_lod *l, const double m[3][3],
                const struct ba_draw *d, struct ba_soft *soft)
{
    double at[3][3];
    shift(at, m, d->x, d->y);
    for (int j = 0; j < 3; j++) {
        at[0][j] = ldexp(at[0][j], -soft->level_x);
        at[1][j] = ldexp(at[1][j], -soft->level_y);
    }
    const struct ba_stamp *t = find_stamp(s, l, ba_stamp_scale(at, l->box, soft, l->path.n));
    return t && ba_stamp_aim(c, t, at, l->box, soft);
}

static int aim_all(struct ba_scratch *s, struct ba_cast *casts, const struct ba_draw *d, int side,
                   const struct ba_soft *soft, struct ba_soft *left)
{
    int n = 0;
    for (int i = 0; i < d->n; i++) {
        const struct ba_item *it = &d->items[i];
        bool stroked = side >= 0 && it->stroke && it->stroke->ready;
        struct ba_lod *l = stroked ? it->edge_lod[side] : side > 0 ? NULL : it->lod;
        struct ba_soft one = *soft;
        if (!l || !l->ready || !l->path.n)
            continue;
        if (!aim(s, &casts[n], l, stroked ? it->edge : it->fill, d, &one))
            return -1;
        if (left->on && fabs(one.var_x - left->var_x) + fabs(one.var_y - left->var_y) > 0.1)
            return -1;
        *left = one;
        n++;
    }
    return n;
}

static bool stamp_fill(struct ba_scratch *s, const struct ba_draw *d, struct ba_bitmap *out,
                       struct ba_soft *soft)
{
    struct ba_cast casts[MOST_CASTS];
    struct ba_soft left = {0};
    int n = soft->on && d->n <= MOST_CASTS ? aim_all(s, casts, d, -1, soft, &left) : 0;
    if (n <= 0 || !ba_stamp_draw(out, casts, n, ba_soft_crop(d->crop, soft), false))
        return false;
    *soft = left;
    return true;
}

static struct ba_path *clean_path(struct ba_scratch *s)
{
    s->path.n = s->path.n_ends = 0;
    return &s->path;
}

static void add_seen(struct ba_path *out, const struct ba_lod *l, const double m[3][3],
                     const struct ba_draw *d)
{
    const struct ba_rect *c = &d->crop;
    if (l && l->ready && c->x0 != -(1 << 20) && !m[2][0] && !m[2][1]) {
        double at[3][3];
        shift(at, m, d->x, d->y);
        const float *b = l->box;
        double k = 1 / at[2][2], mx = (b[0] + b[2]) / 2, my = (b[1] + b[3]) / 2;
        double w = b[2] - mx, h = b[3] - my;
        double x = (at[0][0] * mx + at[0][1] * my + at[0][2]) * k;
        double y = (at[1][0] * mx + at[1][1] * my + at[1][2]) * k;
        double rx = (fabs(at[0][0]) * w + fabs(at[0][1]) * h) * k + 1;
        double ry = (fabs(at[1][0]) * w + fabs(at[1][1]) * h) * k + 1;
        if (x + rx < c->x0 || x - rx > c->x1 || y + ry < c->y0 || y - ry > c->y1)
            return;
    }
    add_lod(out, l, m, d->x, d->y);
}

static void fill_path(struct ba_scratch *s, const struct ba_draw *d)
{
    struct ba_path *path = clean_path(s);
    for (int i = 0; i < d->n; i++) {
        const struct ba_item *it = &d->items[i];
        add_seen(path, it->lod, it->fill, d);
    }
}

static void box_path(struct ba_scratch *s, const struct ba_draw *d)
{
    float xs[] = {0, 64, 64, 0}, ys[] = {0, 0, 64, 64};
    int end = 4;
    struct ba_lod unit = {
        .path = {.x = xs, .y = ys, .end = &end, .n = 4, .n_ends = 1}, .ready = true,
    };
    struct ba_path *path = clean_path(s);
    for (int i = 0; i < d->n; i++)
        add_lod(path, &unit, d->items[i].edge, d->x, d->y);
}

static void border_path(struct ba_scratch *s, const struct ba_draw *d, int side)
{
    struct ba_path *path = clean_path(s);
    for (int i = 0; i < d->n; i++) {
        const struct ba_item *it = &d->items[i];
        if (it->stroke && it->stroke->ready)
            add_seen(path, it->edge_lod[side], it->edge, d);
        else if (!side && !it->round)
            add_seen(path, it->lod, it->fill, d);
    }
}

bool ba_bitmap_join(struct ba_bitmap *a, struct ba_bitmap *b)
{
    if (!b->px)
        return true;
    if (!a->px) {
        *a = *b;
        *b = (struct ba_bitmap) {0};
        return true;
    }
    int x0 = a->x < b->x ? a->x : b->x, y0 = a->y < b->y ? a->y : b->y;
    int x1 = a->x + a->w > b->x + b->w ? a->x + a->w : b->x + b->w;
    int y1 = a->y + a->h > b->y + b->h ? a->y + a->h : b->y + b->h;
    if (x0 != a->x || y0 != a->y || x1 != a->x + a->w || y1 != a->y + a->h) {
        struct ba_bitmap all;
        if (!ba_bitmap_alloc(&all, x0, y0, x1 - x0, y1 - y0))
            return false;
        memset(all.px, 0, bytes(&all));
        ba_bitmap_max(&all, a);
        ba_bitmap_free(a);
        *a = all;
    }
    ba_bitmap_max(a, b);
    ba_bitmap_free(b);
    return true;
}

static bool stamp_border(struct ba_scratch *s, const struct ba_draw *d, struct ba_bitmap side[2],
                         struct ba_soft *soft)
{
    struct ba_cast casts[2][MOST_CASTS];
    struct ba_soft left = {0};
    struct ba_rect crop = ba_soft_crop(d->crop, soft);
    int n[2];
    if (!soft->on || d->n > MOST_CASTS)
        return false;
    for (int k = 0; k < 2; k++) {
        n[k] = aim_all(s, casts[k], d, k, soft, &left);
        if (n[k] < 0)
            return false;
    }
    for (int k = 0; k < 2; k++) {
        if (n[k] && !ba_stamp_draw(&side[k], casts[k], n[k], crop, false)) {
            ba_bitmap_free(&side[0]);
            return false;
        }
    }
    *soft = left;
    return left.on;
}

// Of the letters that have one, see round_border() in layout.c.
static void glow_border(const struct ba_draw *d, struct ba_bitmap *out)
{
    struct ba_rect all = {INT_MAX, INT_MAX, INT_MIN, INT_MIN};
    for (int i = 0; i < d->n; i++) {
        const struct ba_item *it = &d->items[i];
        if (!it->round || !it->glow || !it->glow->f.d)
            continue;
        struct ba_rect b = ba_field_box(&it->glow->f, it->round, d->crop);
        if (b.x0 >= b.x1 || b.y0 >= b.y1)
            continue;
        all.x0 = b.x0 < all.x0 ? b.x0 : all.x0;
        all.y0 = b.y0 < all.y0 ? b.y0 : all.y0;
        all.x1 = b.x1 > all.x1 ? b.x1 : all.x1;
        all.y1 = b.y1 > all.y1 ? b.y1 : all.y1;
    }
    if (all.x0 >= all.x1 || !ba_bitmap_alloc(out, all.x0, all.y0, all.x1 - all.x0, all.y1 - all.y0))
        return;
    memset(out->px, 0, bytes(out));
    for (int i = 0; i < d->n; i++) {
        const struct ba_item *it = &d->items[i];
        if (it->round && it->glow && it->glow->f.d)
            ba_field_draw(out, &it->glow->f, it->round, d->crop);
    }
}

static void raster_border(struct ba_scratch *s, const struct ba_draw *d,
                          struct ba_bitmap *out, struct ba_soft *soft)
{
    struct ba_bitmap side[2] = {0};
    if (!stamp_border(s, d, side, soft)) {
        for (int k = 0; k < 2; k++) {
            border_path(s, d, k);
            ba_raster_soft(s, &side[k], d->crop, soft);
        }
    }
    ba_bitmap_join(&side[0], &side[1]);
    ba_bitmap_free(&side[1]);
    *out = side[0];
}

static bool copy(struct ba_bitmap *dst, const struct ba_bitmap *src)
{
    ba_bitmap_fill(src);
    if (!ba_bitmap_alloc(dst, src->x, src->y, src->w, src->h))
        return false;
    if (src->px)
        memcpy(dst->px, src->px, bytes(src));
    return true;
}

static double variance(int step)
{
    double s = ba_sigma(step);
    return s * s;
}

struct plan {
    bool border, box, edge;
    bool fill, see_fill, see_edge, see_shadow;
    bool in_shadow, cut_edge, cut_shadow, soft_fill;
    double vx, vy;
};

static struct plan plan_mask(const struct ba_draw *d)
{
    int flags = d->filter.flags;
    bool in_border = flags & MASK_FILL_IN_BORDER;
    struct plan p = {
        .border = flags & MASK_BORDER, .box = flags & MASK_BOX,
        .in_shadow = flags & MASK_FILL_IN_SHADOW,
        .see_fill = d->effect || (d->c[0] & 0xff) != 0xff,
        .see_shadow = (flags & MASK_SHADOW) && (d->c[3] & 0xff) != 0xff,
        .vx = variance(d->filter.blur_x), .vy = variance(d->filter.blur_y),
    };
    p.edge = p.border || (p.box && (flags & MASK_SHADOW));
    p.see_edge = p.edge && (d->c[2] & 0xff) != 0xff;
    p.cut_edge = p.edge && !in_border && (p.see_edge || (!p.in_shadow && p.see_shadow));
    p.cut_shadow = p.border && in_border && !p.in_shadow && p.see_shadow;
    p.fill = p.see_fill || p.cut_edge || p.cut_shadow || (p.see_shadow && !p.edge);
    p.soft_fill = !p.border || p.box;
    return p;
}

struct ba_rect ba_join_rects(struct ba_rect a, struct ba_rect b)
{
    return (struct ba_rect) {
        a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0,
        a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1,
    };
}

struct ba_bitmap ba_layer_area(const struct ba_layer *l, struct ba_rect at)
{
    if (!l->w)
        return (struct ba_bitmap) {0};
    int w = l->w + 2 * l->pad_x, h = l->h + 2 * l->pad_y;
    return (struct ba_bitmap) {
        .x = at.x0 - l->pad_x, .y = at.y0 - l->pad_y,
        .w = (w + l->step_x - 1) / l->step_x * l->step_x,
        .h = (h + l->step_y - 1) / l->step_y * l->step_y,
    };
}

static void sketch_edge(struct ba_scratch *s, const struct ba_draw *d, bool box,
                        struct ba_sketch *out, struct ba_rect *at)
{
    if (box) {
        box_path(s, d);
        if (ba_sketch_bounds(&s->path, d->crop, at))
            ba_sketch_path(out, 1, 0, s, at);
        return;
    }
    struct ba_rect side[2];
    bool some[2];
    for (int k = 0; k < 2; k++) {
        border_path(s, d, k);
        some[k] = ba_sketch_bounds(&s->path, d->crop, &side[k]);
    }
    if (!some[0] && !some[1])
        return;
    *at = some[0] && some[1] ? ba_join_rects(side[0], side[1]) : side[some[0] ? 0 : 1];
    if (some[1])
        ba_sketch_path(out, 1, 1, s, at);
    border_path(s, d, 0);
    if (some[0])
        ba_sketch_path(out, 1, 0, s, at);
}

static void set_part(struct ba_sketch *s, struct ba_bitmap *b, int part, int layer,
                     const struct ba_bitmap *hole)
{
    if (!b->w)
        return;
    s->parts[part] = (struct ba_part) {
        .w = b->w, .h = b->h, .layer = layer, .hole = -1,
    };
    if (hole && hole->w) {
        s->parts[part].hole = 0;
        s->parts[part].hole_x = b->x - hole->x;
        s->parts[part].hole_y = b->y - hole->y;
    }
    b->sketch = s;
    b->part = part;
}

static void sketch_mask(struct ba_scratch *s, const struct ba_draw *d, struct ba_mask *m)
{
    struct plan p = plan_mask(d);
    struct ba_sketch *k = m->sketch = ba_sketch_new();
    if (!k)
        return;
    struct ba_rect at;
    struct ba_bitmap fill = {0}, edge = {0};
    int first_edge = 1;
    bool wants_edge = p.see_edge || (p.edge && p.see_shadow);
    if (d->cast) {
        if (p.fill)
            ba_print_letters(k, &fill, d, false);
        first_edge = k->n_prints;
        if (wants_edge)
            ba_print_letters(k, &edge, d, true);
    } else if (p.fill) {
        fill_path(s, d);
        if (ba_sketch_bounds(&s->path, d->crop, &at)) {
            ba_sketch_path(k, 0, 0, s, &at);
            ba_sketch_blur(&k->layers[0], p.soft_fill ? p.vx : 0, p.soft_fill ? p.vy : 0,
                           p.soft_fill ? d->filter.be : 0);
            fill = ba_layer_area(&k->layers[0], at);
        }
    }
    if (wants_edge && !d->cast) {
        sketch_edge(s, d, p.box, k, &at);
        ba_sketch_blur(&k->layers[1], p.vx, p.vy, d->filter.be);
        edge = ba_layer_area(&k->layers[1], at);
    }
    if (p.see_fill) {
        m->fill = fill;
        set_part(k, &m->fill, SKETCH_FILL, 0, NULL);
    }
    if (p.see_edge && (p.border || !p.box)) {
        m->border = edge;
        set_part(k, &m->border, SKETCH_BORDER, first_edge, p.cut_edge ? &fill : NULL);
    }
    if (!p.see_shadow)
        return;
    bool holed = p.cut_shadow || (p.cut_edge && !p.in_shadow);
    double sx = d->filter.shadow_x / 8.0, sy = d->filter.shadow_y / 8.0;
    int ix = ba_floor(sx), iy = ba_floor(sy);
    m->shadow_dx = ix;
    m->shadow_dy = iy;
    if (ix == sx && iy == sy) {
        m->shadow_is_fill = !p.edge && p.see_fill;
        m->shadow_is_border = m->border.sketch && holed == p.cut_edge;
        if (m->shadow_is_fill || m->shadow_is_border)
            return;
    }
    m->shadow = p.edge ? edge : fill;
    set_part(k, &m->shadow, SKETCH_SHADOW, p.edge ? first_edge : 0, holed ? &fill : NULL);
    if (m->shadow.sketch && (ix != sx || iy != sy)) {
        struct ba_part *part = &k->parts[SKETCH_SHADOW];
        part->shift_x = sx - ix;
        part->shift_y = sy - iy;
        m->shadow.w = ++part->w;
        m->shadow.h = ++part->h;
    }
}

static const struct ba_rect everything = {-(1 << 20), -(1 << 20), 1 << 20, 1 << 20};

static struct ba_rect pad(struct ba_rect a, int x0, int y0, int x1, int y1)
{
    return (struct ba_rect) {a.x0 - x0, a.y0 - y0, a.x1 + x1, a.y1 + y1};
}

static struct ba_rect seen_box(const ASS_Renderer *r, const struct ba_sprite *sp,
                               const struct ba_draw *d)
{
    if (r->want_scene || sp->collides || sp->clip_inverse)
        return everything;
    struct ba_rect c = sp->clip;
    c = pad(c, d->x, d->y, -d->x, -d->y);
    if (d->filter.flags & MASK_SHADOW) {
        double x = d->filter.shadow_x / 8.0, y = d->filter.shadow_y / 8.0;
        c = pad(c, ceil(fmax(x, 0)) + 1, ceil(fmax(y, 0)) + 1,
                ceil(fmax(-x, 0)) + 1, ceil(fmax(-y, 0)) + 1);
    }
    return covers(&c, &d->box) ? everything : meet(c, d->box);
}

static void ask(ASS_Renderer *r, struct ba_area *a, struct ba_rect need)
{
    if (need.x0 >= need.x1 || need.y0 >= need.y1)
        need = (struct ba_rect) {0};
    a->need = a->asked == r->frame ? ba_join_rects(a->need, need) : need;
    a->asked = r->frame;
}

static bool grow(struct ba_area *a, bool fresh, bool small)
{
    if (!fresh && covers(&a->have, &a->need))
        return false;
    a->have = fresh && !small ? a->need : everything;
    return true;
}

// Worth drawing whole at once, as it moves.
static bool is_small(const ASS_Renderer *r, const struct ba_draw *d)
{
    const struct ba_rect *b = &d->box;
    return d->moves && (double) (b->x1 - b->x0) * (b->y1 - b->y0) <= 0.125 * r->width * r->height;
}

bool ba_only_vclip(const ASS_Renderer *r, const struct ba_sprite *sp, const struct ba_draw *d)
{
    const struct ba_rect *c = &sp->clip;
    return !sp->clip_inverse && !sp->shift && !d->effect && c->x0 <= 0 && c->y0 <= 0 &&
           c->x1 >= r->width && c->y1 >= r->height;
}

void ba_fit_masks(ASS_Renderer *r)
{
    for (int i = 0; i < r->sprites.n; i++) {
        const struct ba_sprite *sp = &r->sprites.v[i];
        for (int k = 0; k < sp->n; k++) {
            const struct ba_draw *d = &r->draws.v[sp->first + k];
            if (!d->mask)
                continue;
            bool first = d->mask->area.asked != r->frame;
            d->mask->small = (first || d->mask->small) &&
                             (!sp->vclip || ba_only_vclip(r, sp, d));
            ask(r, &d->mask->area, seen_box(r, sp, d));
        }
    }
    for (int i = 0; i < r->mask_jobs.n; i++)
        grow(&r->draws.v[r->mask_jobs.v[i]].mask->area, true,
             is_small(r, &r->draws.v[r->mask_jobs.v[i]]));
    for (int i = 0; i < r->draws.n; i++) {
        const struct ba_draw *d = &r->draws.v[i];
        if (!d->mask || !d->n || !grow(&d->mask->area, false, false))
            continue;
        int *job = ba_push(&r->mask_jobs);
        if (!job)
            return;
        *job = i;
        d->mask->id = ba_new_id(r);
        r->forget = true;
        ba_pick_lods(&r->desks[0], (struct ba_item *) d->items, d);
    }
}

static struct ba_draw cropped(const struct ba_draw *d, const struct ba_area *a, bool soft)
{
    struct ba_draw w = *d;
    if (a->have.x0 == everything.x0)
        return w;
    int x = 1, y = 1;
    if (soft) {
        x = ceil(3 * sqrt(variance(d->filter.blur_x))) + d->filter.be + 2;
        y = ceil(3 * sqrt(variance(d->filter.blur_y))) + d->filter.be + 2;
    }
    w.crop = meet(d->crop, pad(a->have, x, y, x, y));
    return w;
}

static bool copy_part(struct ba_bitmap *dst, const struct ba_bitmap *src, struct ba_rect at)
{
    ba_bitmap_fill(src);
    at = meet(at, (struct ba_rect) {src->x, src->y, src->x + src->w, src->y + src->h});
    if (!src->px || at.x0 >= at.x1 || at.y0 >= at.y1)
        return true;
    if (!ba_bitmap_alloc(dst, at.x0, at.y0, at.x1 - at.x0, at.y1 - at.y0))
        return false;
    for (int y = 0; y < dst->h; y++) {
        memcpy(dst->px + (size_t) y * dst->stride,
               src->px + (size_t) (y + at.y0 - src->y) * src->stride + at.x0 - src->x, dst->w);
    }
    return true;
}

static void rim_job(void *ctx, int i, int worker)
{
    ASS_Renderer *r = ctx;
    struct ba_draw d = r->draws.v[r->rim_jobs.v[i]];
    struct ba_scratch *s = &r->scratch[worker];
    struct ba_soft soft = ba_soft(variance(d.filter.blur_x), variance(d.filter.blur_y), d.filter.be,
                                 d.filter.brief);
    d.x = d.rim_x;
    d.y = d.rim_y;
    raster_border(s, &d, &d.rim->b, &soft);
    ba_bitmap_blur(s, &d.rim->b, &soft);
}

static void mask_job(void *ctx, int i, int worker)
{
    ASS_Renderer *r = ctx;
    const struct ba_draw *d = &r->draws.v[r->mask_jobs.v[i]];
    struct ba_scratch *s = &r->scratch[worker];
    struct ba_mask *m = d->mask;
    if (r->want_scene) {
        sketch_mask(s, d, m);
        if (m->sketch && !d->cast)
            ba_sketch_tiles(m->sketch);
        m->ready = true;
        return;
    }
    struct plan p = plan_mask(d);
    int round = 0;
    for (int i = 0; i < d->n; i++)
        round += d->items[i].round > 0;
    // the letter is only needed for the hole then, and the glow knows where it is
    bool hollow = round && round == d->n && p.cut_edge && !p.see_fill;
    p.fill = p.fill && !hollow;
    const struct ba_soft soft = ba_soft(p.vx, p.vy, d->filter.be, d->filter.brief), sharp = {0};
    const struct ba_draw fill = cropped(d, &m->area, p.soft_fill), edge = cropped(d, &m->area, true);
    s->small = s->hollow && r->small && m->small && !p.cut_edge && !p.cut_shadow;

    if (p.fill && d->cast) {
        ba_cast_letters(&m->fill, &fill, false);
    } else if (p.fill) {
        struct ba_soft left = p.soft_fill ? soft : sharp;
        if (!stamp_fill(s, &fill, &m->fill, &left)) {
            fill_path(s, &fill);
            s->lean = true;
            ba_raster_soft(s, &m->fill, fill.crop, &left);
            s->lean = false;
        }
        ba_bitmap_blur(s, &m->fill, &left);
    }
    if (p.see_edge || (p.edge && p.see_shadow)) {
        struct ba_soft left = soft;
        if (d->cast) {
            ba_cast_letters(&m->border, &edge, true);
        } else if (d->rim) {
            int x = d->x - d->rim_x, y = d->y - d->rim_y;
            copy_part(&m->border, &d->rim->b, pad(m->area.have, -x, -y, x, y));
            m->border.x += d->rim_x - d->x;
            m->border.y += d->rim_y - d->y;
        } else if (p.box) {
            box_path(s, d);
            ba_raster_soft(s, &m->border, edge.crop, &left);
        } else {
            if (round < d->n)
                raster_border(s, &edge, &m->border, &left);
            if (round) {
                struct ba_bitmap glow = {0};
                glow_border(&edge, &glow);
                ba_bitmap_join(&m->border, &glow);
                ba_bitmap_free(&glow);
            }
        }
        if (!d->rim && !d->cast)
            ba_bitmap_blur(s, &m->border, &left);
    }

    for (int i = 0; hollow && i < d->n; i++) {
        if (d->items[i].glow && d->items[i].glow->f.d)
            ba_bitmap_cut(&m->border, &d->items[i].glow->f.shape);
    }
    if (p.cut_edge && !p.in_shadow)
        ba_bitmap_cut(&m->border, &m->fill);
    if (p.see_shadow) {
        double sx = d->filter.shadow_x / 8.0, sy = d->filter.shadow_y / 8.0;
        const struct ba_bitmap *src = p.edge ? &m->border : &m->fill;
        bool whole = !((d->filter.shadow_x | d->filter.shadow_y) & 7);
        struct ba_bitmap holed = {0};
        if (p.cut_shadow && copy(&holed, src)) {
            ba_bitmap_cut(&holed, &m->fill);
            src = &holed;
        }
        m->shadow_dx = whole ? d->filter.shadow_x / 8 : 0;
        m->shadow_dy = whole ? d->filter.shadow_y / 8 : 0;
        if (!whole) {
            ba_bitmap_shift(&m->shadow, src, sx, sy);
        } else if (holed.px) {
            m->shadow = holed;
            holed = (struct ba_bitmap) {0};
        } else if (!p.edge) {
            m->shadow_is_fill = true;
        } else if (p.cut_edge && p.in_shadow) {
            copy(&m->shadow, src);
        } else {
            m->shadow_is_border = true;
        }
        ba_bitmap_free(&holed);
    }
    if (p.cut_edge && p.in_shadow)
        ba_bitmap_cut(&m->border, &m->fill);
    if (p.box && !p.border && !m->shadow_is_border)
        ba_bitmap_free(&m->border);
    m->ready = true;
}

static void clip_job(void *ctx, int i, int worker)
{
    ASS_Renderer *r = ctx;
    struct ba_clip_mask *m = r->clip_jobs.v[i];
    struct ba_scratch *s = &r->scratch[worker];
    ba_path_near(clean_path(s), m->src, m->m, m->tol, &m->crop);
    struct ba_rect at;
    if (!r->want_scene) {
        ba_raster_clip(s, &m->b, m->crop);
    } else if (ba_sketch_bounds(&s->path, m->crop, &at)) {
        struct ba_sketch *k = ba_sketch_new();
        if (k && ba_sketch_path(k, 0, 0, s, &at)) {
            ba_sketch_blur(&k->layers[0], 0, 0, 0);
            m->b = ba_layer_area(&k->layers[0], at);
            set_part(k, &m->b, SKETCH_FILL, 0, NULL);
            ba_sketch_tiles(k);
        } else {
            ba_sketch_unref(k);
        }
    }
    m->ready = true;
}

static void glow_job(void *ctx, int i, int worker)
{
    ASS_Renderer *r = ctx;
    struct ba_glow *g = r->glow_jobs.v[i];
    struct ba_scratch *s = &r->scratch[worker];
    ba_field_free(&g->f);
    s->path.n = s->path.n_ends = 0;
    if (g->lod && g->lod->ready && ba_path_add(&s->path, &g->lod->path, g->m))
        ba_field_make(s, &g->f, g->want);
    g->made = g->want;
    g->queued = 0;
}

void ba_run_shape_jobs(ASS_Renderer *r)
{
    ba_pool_run(r->pool, stroke_job, r, r->stroke_jobs.n);
    ba_pool_run(r->pool, lod_job, r, r->lod_jobs.n);
    ba_pool_run(r->pool, ba_letter_job, r, r->letter_jobs.n);
    for (int i = 0; i < r->letter_jobs.n; i++)
        r->mask_bytes += ba_letter_size(r->letter_jobs.v[i]);
    for (int i = 0; i < r->glow_jobs.n; i++)
        r->mask_bytes -= r->glow_jobs.v[i]->made ? glow_size(r->glow_jobs.v[i]) : 0;
    ba_pool_run(r->pool, glow_job, r, r->glow_jobs.n);
    for (int i = 0; i < r->glow_jobs.n; i++)
        r->mask_bytes += glow_size(r->glow_jobs.v[i]);
    r->stroke_jobs.n = r->lod_jobs.n = r->letter_jobs.n = r->glow_jobs.n = 0;
}

static void clear_grown(ASS_Renderer *r)
{
    for (int i = 0; i < r->mask_jobs.n; i++) {
        struct ba_mask *m = r->draws.v[r->mask_jobs.v[i]].mask;
        if (!m->ready)
            continue;
        r->mask_bytes -= mask_size(m);
        drop_mask(m);
        *m = (struct ba_mask) {.id = m->id, .area = m->area, .small = m->small};
    }
}

void ba_run_jobs(ASS_Renderer *r)
{
    ba_run_shape_jobs(r);
    clear_grown(r);
    ba_pool_run(r->pool, rim_job, r, r->rim_jobs.n);
    for (int i = 0; i < r->rim_jobs.n; i++)
        r->mask_bytes += rim_size(r->draws.v[r->rim_jobs.v[i]].rim);
    r->rim_jobs.n = 0;
    // with threads several could fill in the same one
    bool hollow = r->hollow && r->threads == 1 && !r->want_scene;
    for (int i = 0; i < r->n_scratch; i++)
        r->scratch[i].hollow = hollow;
    ba_pool_run(r->pool, mask_job, r, r->mask_jobs.n);
    for (int i = 0; i < r->n_scratch; i++)
        r->scratch[i].hollow = r->scratch[i].small = false;
    for (int i = 0; i < r->mask_jobs.n; i++)
        r->mask_bytes += mask_size(r->draws.v[r->mask_jobs.v[i]].mask);
    r->mask_jobs.n = 0;
}

void ba_run_clip_masks(ASS_Renderer *r)
{
    for (int i = 0; i < r->clip_jobs.n; i++) {
        struct ba_clip_mask *m = r->clip_jobs.v[i];
        if (m->ready)
            r->mask_bytes -= clip_size(m);
        drop_clip(m);
        m->b = (struct ba_bitmap) {0};
        m->ready = m->queued = false;
    }
    ba_pool_run(r->pool, clip_job, r, r->clip_jobs.n);
    for (int i = 0; i < r->clip_jobs.n; i++)
        r->mask_bytes += clip_size(r->clip_jobs.v[i]);
    r->clip_jobs.n = 0;
}

struct ba_clipped *ba_clip_bitmap(ASS_Renderer *r, const struct ba_bitmap *src, uint64_t id,
                                  const struct ba_clip_mask *clip, int dx, int dy,
                                  bool inverse, bool whole)
{
    whole |= !r->small || r->want_scene || r->threads != 1;
    struct {
        uint64_t id;
        uint32_t clip;
        int dx, dy, how;
    } key = {id, clip->id, dx, dy, inverse | whole << 1};
    bool fresh;
    struct ba_clipped *c = ba_map_get(&r->clipped, &key, sizeof(key), r->frame, &fresh);
    if (fresh) {
        c->src = src;
        c->clip = clip;
        c->dx = dx;
        c->dy = dy;
        c->inverse = inverse;
        c->whole = whole;
        ba_map_publish(&r->clipped, c);
        struct ba_clipped **job = ba_push(&r->cut_jobs);
        if (job)
            *job = c;
    }
    return c;
}

static void sketch_cut(struct ba_clipped *c)
{
    const struct ba_bitmap *a = c->src, *clip = &c->clip->b;
    struct ba_rect at = {a->x, a->y, a->x + a->w, a->y + a->h};
    int x = clip->x - c->dx, y = clip->y - c->dy;
    if (!c->inverse) {
        at.x0 = at.x0 > x ? at.x0 : x;
        at.y0 = at.y0 > y ? at.y0 : y;
        at.x1 = at.x1 < x + clip->w ? at.x1 : x + clip->w;
        at.y1 = at.y1 < y + clip->h ? at.y1 : y + clip->h;
    }
    if (at.x0 >= at.x1 || at.y0 >= at.y1)
        return;
    if (!clip->sketch) {
        c->b = *a;
        ba_sketch_ref(a->sketch);
        return;
    }
    struct ba_sketch *k = ba_sketch_new();
    if (!k)
        return;
    k->src = ba_sketch_ref(a->sketch);
    k->clip = ba_sketch_ref(clip->sketch);
    k->src_part = a->part;
    k->src_x = at.x0 - a->x;
    k->src_y = at.y0 - a->y;
    k->clip_x = at.x0 - x;
    k->clip_y = at.y0 - y;
    k->inverse = c->inverse;
    c->b = (struct ba_bitmap) {
        .x = at.x0, .y = at.y0, .w = at.x1 - at.x0, .h = at.y1 - at.y0,
    };
    set_part(k, &c->b, SKETCH_FILL, 0, NULL);
}

static void cut_job(void *ctx, int i, int worker)
{
    ASS_Renderer *r = ctx;
    struct ba_clipped *c = r->cut_jobs.v[i];
    if (r->want_scene) {
        sketch_cut(c);
        c->ready = true;
        return;
    }
    if (!c->whole) {
        c->ready = ba_bitmap_split(&r->scratch[worker], &c->b, &c->cut, c->src, &c->clip->b,
                                   -c->dx, -c->dy, c->inverse);
        return;
    }
    c->ready = ba_bitmap_mul(&c->b, c->src, &c->clip->b, -c->dx, -c->dy, c->inverse);
}

void ba_run_clips(ASS_Renderer *r)
{
    ba_pool_run(r->pool, cut_job, r, r->cut_jobs.n);
    for (int i = 0; i < r->cut_jobs.n; i++)
        r->mask_bytes += clipped_size(r->cut_jobs.v[i]);
    r->cut_jobs.n = 0;
}
