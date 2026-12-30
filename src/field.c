#include <math.h>
#include <string.h>

#include "cpu.h"
#include "field.h"
#include "neon.h"
#include "spare.h"

#define CELL 8
#define HALF 4.95f          // from the middle of a cell to that of its corner pixels
#define UNIT 64
#define FAR 32000

struct edges {
    float *ax, *ay, *dx, *dy, *inv, *near;
    int *pick;
    int n;
};

void ba_field_free(struct ba_field *f)
{
    if (f->d)
        ba_spare_put((uint8_t *) f->d, f->room);
    ba_bitmap_free(&f->shape);
    *f = (struct ba_field) {0};
}

static void read_edges(struct edges *e, const struct ba_path *p)
{
    for (int k = 0, i = 0; k < p->n_ends; k++) {
        int from = i, end = p->end[k];
        for (; i < end; i++) {
            int j = i + 1 < end ? i + 1 : from;
            float dx = p->x[j] - p->x[i], dy = p->y[j] - p->y[i], l = dx * dx + dy * dy;
            e->ax[e->n] = p->x[i];
            e->ay[e->n] = p->y[i];
            e->dx[e->n] = dx;
            e->dy[e->n] = dy;
            e->inv[e->n++] = l > 1e-12f ? 1 / l : 0;
        }
    }
}

// The squared distance of each edge from x, y; returns the least.
KERNEL("avx2,fma", float, all_near, (const struct edges *restrict e, float x, float y), (e, x, y))
{
    const float *restrict ax = e->ax, *restrict ay = e->ay, *restrict dx = e->dx;
    const float *restrict dy = e->dy, *restrict inv = e->inv;
    float *restrict near = e->near;
    int n = e->n;
    for (int i = 0; i < n; i++) {
        float px = x - ax[i], py = y - ay[i];
        float t = (px * dx[i] + py * dy[i]) * inv[i];
        t = t < 0 ? 0 : t;
        t = t > 1 ? 1 : t;
        px -= t * dx[i];
        py -= t * dy[i];
        near[i] = px * px + py * py;
    }
    float least = 1e30f;
    for (int i = 0; i < n; i++)
        least = near[i] < least ? near[i] : least;
    return least;
}

#ifdef BA_NEON
static void cell(int16_t *out, int stride, const uint8_t *in, int in_stride,
                 const struct edges *e, int n, float x, float y)
{
    static const float ramp[4] = {0, 1, 2, 3};
    const float32x4_t zero = vdupq_n_f32(0), one = vdupq_n_f32(1);
    float32x4_t x0 = vaddq_f32(vdupq_n_f32(x), vld1q_f32(ramp)), x1 = vaddq_f32(x0, vdupq_n_f32(4));
    for (int j = 0; j < CELL; j++, y++, out += stride, in += in_stride) {
        float32x4_t b0 = vdupq_n_f32(1e12f), b1 = b0;
        for (int k = 0; k < n; k++) {
            int i = e->pick[k];
            float py = y - e->ay[i], dx = e->dx[i], dy = e->dy[i], inv = e->inv[i];
            float32x4_t ax = vdupq_n_f32(e->ax[i]), pdy = vdupq_n_f32(py * dy * inv), vy = vdupq_n_f32(py);
            float32x4_t p0 = vsubq_f32(x0, ax), p1 = vsubq_f32(x1, ax);
            float32x4_t t0 = vmlaq_n_f32(pdy, p0, dx * inv), t1 = vmlaq_n_f32(pdy, p1, dx * inv);
            t0 = vminq_f32(vmaxq_f32(t0, zero), one);
            t1 = vminq_f32(vmaxq_f32(t1, zero), one);
            p0 = vmlsq_n_f32(p0, t0, dx);
            p1 = vmlsq_n_f32(p1, t1, dx);
            float32x4_t q0 = vmlsq_n_f32(vy, t0, dy), q1 = vmlsq_n_f32(vy, t1, dy);
            b0 = vminq_f32(b0, vmlaq_f32(vmulq_f32(p0, p0), q0, q0));
            b1 = vminq_f32(b1, vmlaq_f32(vmulq_f32(p1, p1), q1, q1));
        }
        b0 = vmaxq_f32(b0, vdupq_n_f32(1e-8f));
        b1 = vmaxq_f32(b1, vdupq_n_f32(1e-8f));
        float32x4_t r0 = vrsqrteq_f32(b0), r1 = vrsqrteq_f32(b1);
        r0 = vmulq_f32(r0, vrsqrtsq_f32(vmulq_f32(b0, r0), r0));
        r1 = vmulq_f32(r1, vrsqrtsq_f32(vmulq_f32(b1, r1), r1));
        int16x8_t d = vcombine_s16(vqmovn_s32(vcvtq_n_s32_f32(vmulq_f32(b0, r0), 6)),
                                   vqmovn_s32(vcvtq_n_s32_f32(vmulq_f32(b1, r1), 6)));
        // inside where half of the pixel or more is
        int16x8_t m = vmovl_s8(vshr_n_s8(vreinterpret_s8_u8(vld1_u8(in)), 7));
        vst1q_s16(out, vsubq_s16(veorq_s16(d, m), m));
    }
}
#else
KERNEL("avx2,fma", void, cell,
       (int16_t *restrict out, int stride, const uint8_t *restrict in, int in_stride,
        const struct edges *restrict e, int n, float x, float y),
       (out, stride, in, in_stride, e, n, x, y))
{
    for (int j = 0; j < CELL; j++, y++, out += stride, in += in_stride) {
        float best[CELL];
        for (int i = 0; i < CELL; i++)
            best[i] = 1e12f;
        for (int k = 0; k < n; k++) {
            int s = e->pick[k];
            float py = y - e->ay[s], ax = e->ax[s], dx = e->dx[s], dy = e->dy[s], inv = e->inv[s];
            for (int i = 0; i < CELL; i++) {
                float px = x + i - ax, t = (px * dx + py * dy) * inv;
                t = t < 0 ? 0 : t;
                t = t > 1 ? 1 : t;
                float qx = px - t * dx, qy = py - t * dy, l = qx * qx + qy * qy;
                best[i] = l < best[i] ? l : best[i];
            }
        }
        for (int i = 0; i < CELL; i++) {
            float d = sqrtf(best[i]) * UNIT;
            int v = d < FAR ? (int) d : FAR;
            out[i] = in[i] >> 7 ? -v : v;
        }
    }
}
#endif

static void fill_cell(int16_t *out, int stride, int16_t v)
{
    for (int j = 0; j < CELL; j++, out += stride) {
        for (int i = 0; i < CELL; i++)
            out[i] = v;
    }
}

bool ba_field_make(struct ba_scratch *s, struct ba_field *f, double reach)
{
    *f = (struct ba_field) {0};
    const struct ba_path *p = &s->path;
    if (!p->n)
        return true;
    struct ba_bitmap in;
    if (!ba_raster(s, &in, (struct ba_rect) {-(1 << 20), -(1 << 20), 1 << 20, 1 << 20}))
        return false;
    int pad = ceil(reach) + 1;
    int cols = (in.w + 2 * pad + CELL - 1) / CELL, rows = (in.h + 2 * pad + CELL - 1) / CELL;
    f->shape = in;
    f->x = in.x - pad;
    f->y = in.y - pad;
    f->w = f->stride = cols * CELL;
    f->h = rows * CELL;
    size_t area = (size_t) f->w * f->h, room;
    f->d = (int16_t *) ba_spare_get(2 * area, &f->room);
    float *mem = (float *) ba_spare_get(p->n * (6 * sizeof(float) + sizeof(int)) + area, &room);
    bool ok = f->d && mem;
    if (ok) {
        int n = p->n;
        struct edges e = {mem, mem + n, mem + 2 * n, mem + 3 * n, mem + 4 * n, mem + 5 * n,
                          (int *) (mem + 6 * n), 0};
        uint8_t *full = (uint8_t *) (e.pick + n);
        memset(full, 0, area);
        for (int y = 0; y < in.h; y++)
            memcpy(full + (size_t) (y + pad) * f->w + pad, in.px + (size_t) y * in.stride, in.w);
        read_edges(&e, p);
        for (int r = 0; r < rows; r++) {
            for (int c = 0; c < cols; c++) {
                size_t at = (size_t) r * CELL * f->w + c * CELL;
                float x = f->x + c * CELL + 0.5f, y = f->y + r * CELL + 0.5f;
                float least = sqrtf(all_near(&e, x + 3.5f, y + 3.5f));
                bool inside = full[at + 3 * f->w + 3] >> 7;
                if (least > HALF + (inside ? 1 : reach + 1)) {
                    fill_cell(f->d + at, f->w, inside ? -FAR : FAR);
                    continue;
                }
                float most = (least + 2 * HALF) * (least + 2 * HALF);
                int k = 0;
                for (int i = 0; i < e.n; i++) {
                    e.pick[k] = i;
                    k += e.near[i] <= most;
                }
                cell(f->d + at, f->w, full + at, f->w, &e, k, x, y);
            }
        }
    }
    if (mem)
        ba_spare_put((uint8_t *) mem, room);
    if (!ok)
        ba_field_free(f);
    return ok;
}

struct ba_rect ba_field_box(const struct ba_field *f, double r, struct ba_rect crop)
{
    int pad = ceil(r + 0.5);
    struct ba_rect b = {f->shape.x - pad, f->shape.y - pad, f->shape.x + f->shape.w + pad, f->shape.y + f->shape.h + pad};
    b.x0 = b.x0 > f->x ? b.x0 : f->x;
    b.y0 = b.y0 > f->y ? b.y0 : f->y;
    b.x1 = b.x1 < f->x + f->w ? b.x1 : f->x + f->w;
    b.y1 = b.y1 < f->y + f->h ? b.y1 : f->y + f->h;
    b.x0 = b.x0 > crop.x0 ? b.x0 : crop.x0;
    b.y0 = b.y0 > crop.y0 ? b.y0 : crop.y0;
    b.x1 = b.x1 < crop.x1 ? b.x1 : crop.x1;
    b.y1 = b.y1 < crop.y1 ? b.y1 : crop.y1;
    return b;
}

KERNEL("avx2", void, draw_row, (uint8_t *restrict out, const int16_t *restrict d, int r, int n), (out, d, r, n))
{
    int i = 0;
#ifdef BA_NEON
    int16x8_t rr = vdupq_n_s16(r);
    for (; i + 16 <= n; i += 16) {
        int16x8_t a = vqshlq_n_s16(vqsubq_s16(rr, vld1q_s16(d + i)), 2);
        int16x8_t b = vqshlq_n_s16(vqsubq_s16(rr, vld1q_s16(d + i + 8)), 2);
        vst1q_u8(out + i, vmaxq_u8(vld1q_u8(out + i), vcombine_u8(vqmovun_s16(a), vqmovun_s16(b))));
    }
#endif
    for (; i < n; i++) {
        int v = (r - d[i]) * 4;
        v = v < 0 ? 0 : v > 255 ? 255 : v;
        out[i] = v > out[i] ? v : out[i];
    }
}

void ba_field_draw(struct ba_bitmap *b, const struct ba_field *f, double r, struct ba_rect crop)
{
    struct ba_rect o = ba_field_box(f, r, crop);
    int level = r * UNIT + UNIT / 2 + 0.5;
    for (int y = o.y0; y < o.y1 && o.x0 < o.x1; y++) {
        draw_row(b->px + (size_t) (y - b->y) * b->stride + (o.x0 - b->x),
                 f->d + (size_t) (y - f->y) * f->stride + (o.x0 - f->x), level, o.x1 - o.x0);
    }
}
