#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "num.h"
#include "render.h"

#define FINER 1.0
#define SOFT_TEXELS 1.0
#define MOST_TEXELS 60000
#define MOST_BEND 4
#define SIZES 4
#define BLURS 8
#define NO_BLUR -100000
#define MARGIN 2

static double sigma(int step, int be)
{
    double s = ba_sigma(step);
    return sqrt(s * s + be * 0.5);
}

static const struct ba_spread *spread_of(struct ba_desk *desk, const struct ba_filter *f)
{
    struct ba_spread *s = &desk->spread;
    if (!s->known || s->blur_x != f->blur_x || s->blur_y != f->blur_y || s->be != f->be)
        *s = (struct ba_spread) {
            true, f->blur_x, f->blur_y, f->be, sigma(f->blur_x, f->be), sigma(f->blur_y, f->be),
        };
    return s;
}

static int blur_level(double s)
{
    return s < 0.05 ? NO_BLUR : ba_notch(s, BLURS, 0.5);
}

static double blur_of(int level)
{
    return level == NO_BLUR ? 0 : ba_notch_value(level, BLURS);
}

static bool make_key(struct ba_letter_key *k, const struct ba_item *it, double w, double h,
                     double sx, double sy, double bx, double by, const struct ba_stroke *stroke)
{
    double least = bx < by ? bx : by, fine = least > SOFT_TEXELS ? SOFT_TEXELS / least : 1;
    *k = (struct ba_letter_key) {
        .shape = it->shape->id,
        .stroke = stroke ? stroke->id : 0,
        .size = ba_notch(FINER * (sx > sy ? sx : sy) * fine, SIZES, 0.999),
        .blur_x = blur_level(bx / sx),
        .blur_y = blur_level(by / sy),
    };
    double scale = ba_notch_value(k->size, SIZES), grow_x = 3 * bx / sx, grow_y = 3 * by / sy;
    if (stroke) {
        grow_x += stroke->bx / stroke->sx;
        grow_y += stroke->by / stroke->sy;
    }
    return ((w + 2 * grow_x) * scale + 6) * ((h + 2 * grow_y) * scale + 6) < MOST_TEXELS;
}

static struct ba_letter *find_letter(struct ba_desk *desk, const struct ba_item *it, bool border)
{
    ASS_Renderer *r = desk->r;
    const struct ba_letter_key *k = &it->key[border];
    bool fresh;
    struct ba_letter *l = ba_map_get(&r->letters, k, sizeof(*k), r->frame, &fresh);
    if (!fresh)
        return l;
    l->scale = ba_notch_value(k->size, SIZES);
    double x = blur_of(k->blur_x) * l->scale, y = blur_of(k->blur_y) * l->scale;
    l->var_x = x * x;
    l->var_y = y * y;
    l->stroke = k->stroke ? it->stroke : NULL;
    double detail = l->scale / (1 + 0.5 * fmin(x, y));
    if (l->stroke) {
        for (int i = 0; i < 2; i++) {
            if (!l->stroke->ready || l->stroke->o[i].n_pts)
                l->lod[i] = ba_find_lod(desk, l->stroke->id, i, &l->stroke->o[i],
                                        detail / fmin(l->stroke->sx, l->stroke->sy), l->stroke->brief);
        }
    } else {
        l->lod[0] = ba_find_lod(desk, it->shape->id, 0, &it->shape->o, detail, false);
    }
    ba_map_publish(&r->letters, l);
    struct ba_letter **job = ba_push(&desk->letter_jobs);
    if (job)
        *job = l;
    return l;
}

bool ba_letters_fit(struct ba_desk *desk, struct ba_item *items, const struct ba_draw *w)
{
    if (w->n > BA_MOST_CASTS || (w->filter.flags & MASK_BOX))
        return false;
    const struct ba_spread *blur = spread_of(desk, &w->filter);
    bool border = w->filter.flags & MASK_BORDER;
    for (int i = 0; i < w->n; i++) {
        struct ba_item *it = &items[i];
        const struct ba_rect *b = &it->shape->box;
        const float box[4] = {b->x0, b->y0, b->x1, b->y1};
        double sx, sy, wide = box[2] - box[0], tall = box[3] - box[1];
        if (!ba_stamp_fits(it->fill, box, MOST_BEND, &sx, &sy) ||
            !make_key(&it->key[0], it, wide, tall, sx, sy, border ? 0 : blur->sx,
                      border ? 0 : blur->sy, NULL) ||
            (border && !make_key(&it->key[1], it, wide, tall, sx, sy, blur->sx, blur->sy,
                                 it->stroke)))
            return false;
    }
    return true;
}

void ba_find_letters(struct ba_desk *desk, struct ba_item *items, const struct ba_draw *w)
{
    for (int i = 0; i < w->n; i++) {
        items[i].letter[0] = find_letter(desk, &items[i], false);
        if (w->filter.flags & MASK_BORDER)
            items[i].letter[1] = find_letter(desk, &items[i], true);
    }
}

static const struct ba_rect all = {-(1 << 20), -(1 << 20), 1 << 20, 1 << 20};

static bool side_path(struct ba_scratch *s, const struct ba_letter *l, int side)
{
    double sx = l->scale, sy = l->scale;
    if (l->stroke) {
        sx /= l->stroke->sx;
        sy /= l->stroke->sy;
    }
    double m[3][3] = {{sx, 0, 0}, {0, sy, 0}, {0, 0, 1}};
    const struct ba_lod *lod = l->lod[side];
    s->path.n = s->path.n_ends = 0;
    return lod && lod->ready && ba_path_add(&s->path, &lod->path, m);
}

static void sketch_letter(struct ba_scratch *s, struct ba_letter *l)
{
    struct ba_rect side[2], at;
    bool some[2];
    for (int k = 0; k < 2; k++)
        some[k] = side_path(s, l, k) && ba_sketch_bounds(&s->path, all, &side[k]);
    if (!some[0] && !some[1])
        return;
    at = some[0] && some[1] ? ba_join_rects(side[0], side[1]) : side[some[1]];
    struct ba_sketch *k = ba_sketch_new();
    if (!k)
        return;
    for (int i = 0; i < 2; i++) {
        if (some[i] && side_path(s, l, i))
            ba_sketch_path(k, 0, i, s, &at);
    }
    ba_sketch_blur(&k->layers[0], l->var_x, l->var_y, 0);
    struct ba_bitmap area = ba_layer_area(&k->layers[0], at);
    l->stamp = (struct ba_stamp) {
        .x = area.x - MARGIN, .y = area.y - MARGIN,
        .w = area.w + 2 * MARGIN, .h = area.h + 2 * MARGIN, .scale = l->scale,
    };
    k->parts[0] = (struct ba_part) {
        .w = l->stamp.w, .h = l->stamp.h, .hole = -1, .margin = MARGIN,
    };
    l->sketch = k;
}

void ba_letter_job(void *ctx, int i, int worker)
{
    ASS_Renderer *r = ctx;
    struct ba_letter *l = r->letter_jobs.v[i];
    struct ba_scratch *s = &r->scratch[worker];
    if (r->want_scene) {
        sketch_letter(s, l);
        return;
    }
    struct ba_soft soft = ba_soft(l->var_x, l->var_y, 0, false);
    struct ba_bitmap side[2] = {0};
    for (int k = 0; k < 2; k++) {
        if (side_path(s, l, k))
            ba_raster_soft(s, &side[k], all, &soft);
    }
    ba_bitmap_join(&side[0], &side[1]);
    ba_bitmap_free(&side[1]);
    ba_bitmap_blur(s, &side[0], &soft);
    ba_stamp_pack(&l->stamp, &side[0], l->scale);
    ba_bitmap_free(&side[0]);
}

static int place_letters(struct ba_cast *casts, struct ba_sketch **from, const struct ba_draw *d,
                         bool border)
{
    int n = 0;
    for (int i = 0; i < d->n; i++) {
        const struct ba_item *it = &d->items[i];
        const struct ba_letter *l = it->letter[border];
        if (!l || !l->stamp.w)
            continue;
        double at[3][3];
        for (int j = 0; j < 3; j++) {
            at[0][j] = it->fill[0][j] - it->fill[2][j] * d->x;
            at[1][j] = it->fill[1][j] - it->fill[2][j] * d->y;
            at[2][j] = it->fill[2][j];
        }
        from[n] = l->sketch;
        n += ba_stamp_place(&casts[n], &l->stamp, at);
    }
    return n;
}

void ba_print_letters(struct ba_sketch *k, struct ba_bitmap *out, const struct ba_draw *d,
                      bool border)
{
    struct ba_cast casts[BA_MOST_CASTS];
    struct ba_sketch *from[BA_MOST_CASTS];
    int n = place_letters(casts, from, d, border);
    if (!n)
        return;
    struct ba_rect at = ba_stamp_box(casts, n, d->crop);
    if (at.x0 >= at.x1 || at.y0 >= at.y1)
        return;
    struct ba_print *p = realloc(k->prints, (k->n_prints + n) * sizeof(*p));
    if (!p)
        return;
    k->prints = p;
    k->size += n * sizeof(*p);
    for (int i = 0; i < n; i++) {
        const double (*m)[3] = casts[i].m;
        p = &k->prints[k->n_prints++];
        *p = (struct ba_print) {.letter = ba_sketch_ref(from[i]), .last = i == n - 1};
        for (int j = 0; j < 3; j++) {
            double c = m[j][0] * (at.x0 + 0.5) + m[j][1] * (at.y0 + 0.5) + m[j][2];
            p->m[j][0] = m[j][0];
            p->m[j][1] = m[j][1];
            p->m[j][2] = c;
        }
    }
    *out = (struct ba_bitmap) {
        .x = at.x0, .y = at.y0, .w = at.x1 - at.x0, .h = at.y1 - at.y0,
    };
}

bool ba_cast_letters(struct ba_bitmap *out, const struct ba_draw *d, bool border)
{
    struct ba_cast casts[BA_MOST_CASTS];
    struct ba_sketch *from[BA_MOST_CASTS];
    int n = place_letters(casts, from, d, border);
    return !n || ba_stamp_draw(out, casts, n, d->crop, true);
}

void ba_letter_drop(void *v)
{
    struct ba_letter *l = v;
    ba_stamp_free(&l->stamp);
    ba_sketch_unref(l->sketch);
}

size_t ba_letter_size(const void *v)
{
    const struct ba_letter *l = v;
    return sizeof(*l) + (l->sketch ? l->sketch->size : 2 * (size_t) l->stamp.w * l->stamp.h);
}
