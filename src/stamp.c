#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "stamp.h"

#define FINER 1.5
#define SPREAD 0.75
#define PIXEL (1.0 / 12)
#define MARGIN 3
#define POINTS 40
#define POINT_COST 5
#define MOST_TEXELS (1 << 16)
#define MOST_BEND 1

typedef uint16_t shorts __attribute__((vector_size(4 * LANES)));

struct slope {
    double xx, xy, yx, yy, tilt;
};

static bool slope_at(struct slope *d, const double m[3][3], const float box[4])
{
    double x = (box[0] + box[2]) / 2, y = (box[1] + box[3]) / 2;
    double z = m[2][0] * x + m[2][1] * y + m[2][2];
    double off = fabs(m[2][0] * (box[2] - x)) + fabs(m[2][1] * (box[3] - y));
    double lo = z - off, hi = z + off;
    if (lo < 0.0625 || hi > 1.2 * lo)
        return false;
    d->tilt = hi / lo - 1;
    double at_x = (m[0][0] * x + m[0][1] * y + m[0][2]) / z;
    double at_y = (m[1][0] * x + m[1][1] * y + m[1][2]) / z;
    d->xx = (m[0][0] - at_x * m[2][0]) / z;
    d->xy = (m[0][1] - at_x * m[2][1]) / z;
    d->yx = (m[1][0] - at_y * m[2][0]) / z;
    d->yy = (m[1][1] - at_y * m[2][1]) / z;
    return true;
}

double ba_stamp_scale(const double m[3][3], const float box[4], const struct ba_soft *soft,
                      int points)
{
    struct slope d;
    if (!soft->on || points < POINTS || !slope_at(&d, m, box))
        return 0;
    double w = box[2] - box[0], h = box[3] - box[1];
    double wide = w * fabs(d.xx) + h * fabs(d.xy), tall = w * fabs(d.yx) + h * fabs(d.yy);
    if ((points - POINTS) * POINT_COST < (wide + 3) * (tall + 3) || wide * d.tilt > MOST_BEND)
        return 0;
    double major = fmax(hypot(d.xx, d.yx), hypot(d.xy, d.yy));
    double minor = fabs(d.xx * d.yy - d.xy * d.yx) / fmax(major, 1e-12);
    double k = SPREAD / (FINER * FINER);
    if (minor < 0.7 * major || k > soft->var_x + PIXEL || k > soft->var_y + PIXEL)
        return 0;
    return FINER * major;
}

static inline uint32_t blend(const uint8_t *a, const uint8_t *b, const uint8_t *c, int x)
{
    int sum = a[x - 1] + a[x + 1] + c[x - 1] + c[x + 1];
    return (sum + 2 * (a[x] + b[x - 1] + b[x + 1] + c[x]) + 4 * b[x] + 8) >> 4;
}

bool ba_stamp_make(struct ba_scratch *s, struct ba_stamp *t, const struct ba_path *p,
                   const float box[4], double scale)
{
    double w = (box[2] - box[0]) * scale + 1, h = (box[3] - box[1]) * scale + 1;
    if (!((w + 2 * MARGIN + 2) * (h + 2 * MARGIN + 2) < MOST_TEXELS))
        return false;
    int x0 = floor(box[0] * scale) - MARGIN, y0 = floor(box[1] * scale) - MARGIN;
    double m[3][3] = {{scale, 0, -x0}, {0, scale, -y0}, {0, 0, 1}};
    struct ba_rect all = {0, 0, ceil(w) + 2 * MARGIN + 1, ceil(h) + 2 * MARGIN + 1};
    struct ba_bitmap b;
    s->path.n = s->path.n_ends = 0;
    if (!ba_path_add(&s->path, p, m) || !ba_raster(s, &b, all))
        return false;
    int stride = all.x1;
    uint8_t *flat = calloc(2 * (size_t) stride, all.y1);
    t->px = calloc((size_t) stride * all.y1 + 1, 2);
    if (!flat || !t->px) {
        free(flat);
        free(t->px);
        t->px = NULL;
        ba_bitmap_free(&b);
        return false;
    }
    uint8_t *soft = flat + (size_t) stride * all.y1;
    for (int y = 0; y < b.h; y++)
        memcpy(flat + (size_t) (b.y + y) * stride + b.x, b.px + (size_t) y * b.stride, b.w);
    ba_bitmap_free(&b);
    for (int y = 1; y < all.y1 - 1; y++) {
        const uint8_t *row = flat + (size_t) y * stride;
        for (int x = 1; x < stride - 1; x++)
            soft[(size_t) y * stride + x] = blend(row - stride, row, row + stride, x);
    }
    for (int y = 0; y < all.y1 - 1; y++) {
        const uint8_t *a = soft + (size_t) y * stride, *c = a + stride;
        for (int x = 0; x < stride - 1; x++)
            t->px[(size_t) y * stride + x] = a[x] | c[x] << 8;
    }
    free(flat);
    t->w = all.x1;
    t->h = all.y1;
    t->x = x0;
    t->y = y0;
    t->scale = scale;
    return true;
}

void ba_stamp_free(struct ba_stamp *t)
{
    free(t->px);
    *t = (struct ba_stamp) {0};
}

static bool invert(double out[3][3], const double m[3][3])
{
    for (int i = 0; i < 3; i++) {
        int a = (i + 1) % 3, b = (i + 2) % 3;
        for (int j = 0; j < 3; j++) {
            int c = (j + 1) % 3, d = (j + 2) % 3;
            out[j][i] = m[a][c] * m[b][d] - m[a][d] * m[b][c];
        }
    }
    double det = m[0][0] * out[0][0] + m[0][1] * out[1][0] + m[0][2] * out[2][0];
    if (!(fabs(det) > 1e-30))
        return false;
    for (int i = 0; i < 9; i++)
        out[i / 3][i % 3] /= det;
    return true;
}

bool ba_stamp_fits(const double m[3][3], const float box[4], double bend, double *sx, double *sy)
{
    struct slope d;
    if (!slope_at(&d, m, box))
        return false;
    double w = box[2] - box[0], h = box[3] - box[1];
    *sx = sqrt(d.xx * d.xx + d.yx * d.yx);
    *sy = sqrt(d.xy * d.xy + d.yy * d.yy);
    return (w * fabs(d.xx) + h * fabs(d.xy)) * d.tilt <= bend &&
           fabs(d.xx * d.yy - d.xy * d.yx) > 0.5 * *sx * *sy && *sx < 4 * *sy && *sy < 4 * *sx;
}

bool ba_stamp_pack(struct ba_stamp *t, const struct ba_bitmap *b, double scale)
{
    int w = b->w + 3, h = b->h + 3;
    if (!b->px || !(t->px = calloc((size_t) w * h + 1, 2)))
        return false;
    uint8_t *flat = calloc(w + 1, h + 1);
    if (!flat) {
        ba_stamp_free(t);
        return false;
    }
    int stride = w + 1;
    for (int y = 0; y < b->h; y++)
        memcpy(flat + (size_t) (y + 2) * stride + 2, b->px + (size_t) y * b->stride, b->w);
    for (int y = 0; y < h; y++) {
        const uint8_t *a = flat + (size_t) y * stride, *c = a + stride;
        for (int x = 0; x < w; x++)
            t->px[(size_t) y * w + x] = a[x] | c[x] << 8;
    }
    free(flat);
    t->w = w;
    t->h = h;
    t->x = b->x - 2;
    t->y = b->y - 2;
    t->scale = scale;
    return true;
}

bool ba_stamp_place(struct ba_cast *c, const struct ba_stamp *t, const double m[3][3])
{
    double back[3][3];
    if (!invert(back, m))
        return false;
    for (int j = 0; j < 3; j++) {
        c->m[0][j] = back[0][j] * t->scale - (t->x + 0.5) * back[2][j];
        c->m[1][j] = back[1][j] * t->scale - (t->y + 0.5) * back[2][j];
        c->m[2][j] = back[2][j];
    }
    double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    for (int i = 0; i < 4; i++) {
        double x = (t->x + (i & 1 ? t->w - 1 : 1)) / t->scale;
        double y = (t->y + (i & 2 ? t->h - 1 : 1)) / t->scale;
        double z = m[2][0] * x + m[2][1] * y + m[2][2];
        if (z < 0.03)
            return false;
        double px = (m[0][0] * x + m[0][1] * y + m[0][2]) / z;
        double py = (m[1][0] * x + m[1][1] * y + m[1][2]) / z;
        x0 = px < x0 ? px : x0;
        y0 = py < y0 ? py : y0;
        x1 = px > x1 ? px : x1;
        y1 = py > y1 ? py : y1;
    }
    if (!(x0 > -1e6 && y0 > -1e6 && x1 < 1e6 && y1 < 1e6))
        return false;
    c->stamp = t;
    c->box = (struct ba_rect) {floor(x0), floor(y0), ceil(x1), ceil(y1)};
    return true;
}

bool ba_stamp_aim(struct ba_cast *c, const struct ba_stamp *t, const double m[3][3],
                  const float box[4], struct ba_soft *soft)
{
    struct slope d;
    double k = SPREAD / (t->scale * t->scale);
    if (!slope_at(&d, m, box) || !ba_stamp_place(c, t, m))
        return false;
    soft->var_x = fmax(soft->var_x + PIXEL - k * (d.xx * d.xx + d.xy * d.xy), 0);
    soft->var_y = fmax(soft->var_y + PIXEL - k * (d.yx * d.yx + d.yy * d.yy), 0);
    return true;
}

struct walk {
    int32_t u, v, du, dv;
};

typedef uint8_t bytes __attribute__((vector_size(LANES)));

KERNEL("avx2", void, add_span,
       (uint8_t *restrict d, const uint16_t *restrict px, int w, int h, struct walk k, int n),
       (d, px, w, h, k, n))
{
    ints lane, zero = {0}, right = zero + (w - 1), low = zero + (h - 1);
    for (int i = 0; i < LANES; i++)
        lane[i] = i;
    ints u = k.u + lane * k.du, v = k.v + lane * k.dv;
    for (int x = 0; x < n; x += LANES) {
        ints at_x = u >> 16, at_y = v >> 16, texel;
        at_x = (ints) PICK(at_x > zero, at_x, zero);
        at_x = (ints) PICK(at_x < right, at_x, right);
        at_y = (ints) PICK(at_y > zero, at_y, zero);
        at_y = (ints) PICK(at_y < low, at_y, low);
        ints at = (ints) ((shorts) at_y * (uint16_t) w) + at_x;
        for (int i = 0; i < LANES; i++) {
            int32_t pair;
            memcpy(&pair, px + at[i], 4);
            texel[i] = pair;
        }
        ints fx = u >> 8 & 255, fy = v >> 8 & 255;
        shorts sy = (shorts) (fy | fy << 16);
        shorts sx = (shorts) ((256 - fx) | fx << 16);
        shorts top = (shorts) (texel & 0xff00ff), below = (shorts) texel >> 8;
        shorts mixed = (top * (256 - sy) + below * sy) >> 8;
        ints sum = (ints) (mixed * sx);
        sum = ((sum & 0xffff) + (sum >> 16 & 0xffff) + 128) >> 8;
        bytes old;
        memcpy(&old, d + x, LANES);
        sum += __builtin_convertvector(old, ints);
        sum = (ints) PICK(sum < 255, sum, zero + 255);
        old = __builtin_convertvector(sum, bytes);
        memcpy(d + x, &old, LANES);
        u += k.du * LANES;
        v += k.dv * LANES;
    }
}

static void clip_walk(double *from, double *to, double at, double step, double most)
{
    if (fabs(step) < 1e-9) {
        if (at <= 0 || at >= most)
            *to = -1e9;
        return;
    }
    double per = 1 / step, a = -at * per, b = (most - at) * per;
    double lo = a < b ? a : b, hi = a < b ? b : a;
    *from = lo > *from ? lo : *from;
    *to = hi < *to ? hi : *to;
}

static void cast(struct ba_bitmap *out, const struct ba_cast *c)
{
    const struct ba_stamp *t = c->stamp;
    const double (*m)[3] = c->m;
    int x0 = c->box.x0 > out->x ? c->box.x0 : out->x, x1 = c->box.x1;
    int y0 = c->box.y0 > out->y ? c->box.y0 : out->y, y1 = c->box.y1;
    x1 = x1 < out->x + out->w ? x1 : out->x + out->w;
    y1 = y1 < out->y + out->h ? y1 : out->y + out->h;
    int n = x1 - x0;
    bool flat = !m[2][0] && !m[2][1];
    double px = x0 + 0.5, k = 1 / m[2][2], per = 1.0 / n;
    double du = m[0][0] * k, dv = m[1][0] * k;
    for (int y = y0; y < y1; y++) {
        double py = y + 0.5, u = m[0][0] * px + m[0][1] * py + m[0][2];
        double v = m[1][0] * px + m[1][1] * py + m[1][2];
        if (flat) {
            u *= k;
            v *= k;
        } else {
            double z = m[2][0] * px + m[2][1] * py + m[2][2];
            double one = 1 / z, last = 1 / (z + m[2][0] * n);
            double end_u = (u + m[0][0] * n) * last, end_v = (v + m[1][0] * n) * last;
            u *= one;
            v *= one;
            du = (end_u - u) * per;
            dv = (end_v - v) * per;
        }
        double from = 0, to = n;
        clip_walk(&from, &to, u, du, t->w);
        clip_walk(&from, &to, v, dv, t->h);
        if (from >= to)
            continue;
        int a = from, b = to + 1;
        b = b < n ? b : n;
        a -= (x0 - out->x + a) % LANES;
        struct walk w = {(u + a * du) * 65536, (v + a * dv) * 65536, du * 65536, dv * 65536};
        add_span(out->px + (size_t) (y - out->y) * out->stride + x0 - out->x + a,
                 t->px, t->w, t->h, w, b - a);
    }
}

struct ba_rect ba_stamp_box(const struct ba_cast *casts, int n, struct ba_rect crop)
{
    struct ba_rect at = casts[0].box;
    for (int i = 1; i < n; i++) {
        const struct ba_rect *b = &casts[i].box;
        at.x0 = b->x0 < at.x0 ? b->x0 : at.x0;
        at.y0 = b->y0 < at.y0 ? b->y0 : at.y0;
        at.x1 = b->x1 > at.x1 ? b->x1 : at.x1;
        at.y1 = b->y1 > at.y1 ? b->y1 : at.y1;
    }
    at.x0 = at.x0 > crop.x0 ? at.x0 : crop.x0;
    at.y0 = at.y0 > crop.y0 ? at.y0 : crop.y0;
    at.x1 = at.x1 < crop.x1 ? at.x1 : crop.x1;
    at.y1 = at.y1 < crop.y1 ? at.y1 : crop.y1;
    return at;
}

bool ba_stamp_draw(struct ba_bitmap *out, const struct ba_cast *casts, int n,
                   struct ba_rect crop, bool map)
{
    struct ba_rect at = ba_stamp_box(casts, n, crop);
    int w = at.x1 - at.x0, h = at.y1 - at.y0;
    // small ones are not worth cutting up
    map = map && w >= 48 && h >= 48;
    if (!(map ? ba_bitmap_alloc_map : ba_bitmap_alloc)(out, at.x0, at.y0, w, h))
        return false;
    if (!out->px)
        return true;
    memset(out->px, 0, (size_t) out->stride * out->h);
    for (int i = 0; i < n; i++)
        cast(out, &casts[i]);
    if (map)
        ba_bitmap_classify(out);
    return true;
}
