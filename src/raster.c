#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "neon.h"
#include "num.h"
#include "raster.h"
#include "spare.h"
#include "sys.h"

#define ALIGN 64
#define BAND_CELLS (1 << 16)
#define BLUR_KEEP 0.5
#define HALF_FROM 1.0     // variance from which they are drawn at half of the size
#define HALF_BRIEF 0.4    // the same for what is seen in one frame: a little softer than it should be
#define QUAD_FROM 2.5     // variance from which shapes are drawn at a quarter of the size
#define BLANK 1
#define FULL 2
#define EDGE 3
#define SPILL 3
#define EDGES 128
#define MAX_PIECES 12
#define STEEP 1.5f

static int align_up(int v, int a)
{
    return (v + a - 1) & ~(a - 1);
}

static void *alloc_aligned(size_t size)
{
    return ba_aligned_alloc(ALIGN, (size + ALIGN - 1) & ~(size_t) (ALIGN - 1));
}

static uint64_t next_serial(void)
{
    static uint64_t last = 1;
    return __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED);
}

static bool alloc_bitmap(struct ba_bitmap *b, int x, int y, int w, int h, bool with_map)
{
    *b = (struct ba_bitmap) {.x = x, .y = y};
    if (w <= 0 || h <= 0)
        return true;
    int stride = align_up(w, ALIGN);
    if (h > INT32_MAX / 2 / stride)
        return false;
    int cols = (w + 15) / 16;
    size_t map = with_map ? (size_t) cols * ((h + 15) / 16) : 0;
    b->px = ba_spare_get((size_t) stride * h + map, &b->room);
    if (!b->px)
        return false;
    b->w = w;
    b->h = h;
    b->stride = stride;
    b->serial = next_serial();
    b->flat = with_map ? b->px + (size_t) stride * h : NULL;
    b->flat_cols = cols;
    return true;
}

bool ba_bitmap_alloc(struct ba_bitmap *b, int x, int y, int w, int h)
{
    return alloc_bitmap(b, x, y, w, h, false);
}

bool ba_bitmap_alloc_map(struct ba_bitmap *b, int x, int y, int w, int h)
{
    return alloc_bitmap(b, x, y, w, h, true);
}

void ba_bitmap_free(struct ba_bitmap *b)
{
    if (b->by)
        ba_spare_put(b->flat, b->flat_room);
    ba_spare_put(b->px, b->room);
    *b = (struct ba_bitmap) {0};
}

// Writes the flat blocks that were left out, for those who read pixels and not the map.
static bool enlarge(struct ba_bitmap *b);

void ba_bitmap_fill(const struct ba_bitmap *b)
{
    if (b->by && !enlarge((struct ba_bitmap *) b))
        ba_bitmap_free((struct ba_bitmap *) b);
    if (!b->hollow)
        return;
    for (int y = 0; y < b->h; y += 16) {
        const uint8_t *row = b->flat + (size_t) (y / 16) * b->flat_cols;
        int rows = b->h - y < 16 ? b->h - y : 16;
        for (int c = 0, end; c < b->flat_cols; c = end) {
            for (end = c + 1; end < b->flat_cols && row[end] == row[c];)
                end++;
            int x = 16 * c, n = (16 * end < b->w ? 16 * end : b->w) - x;
            for (int k = 0; row[c] < 2 && k < rows; k++)
                memset(b->px + (size_t) (y + k) * b->stride + x, row[c] ? 255 : 0, n);
        }
    }
    ((struct ba_bitmap *) b)->hollow = false;
}

static float lesser(float a, float b)
{
    return a < b ? a : b;
}

static float greater(float a, float b)
{
    return a > b ? a : b;
}

struct band {
    float *acc;
    uint8_t *hit;
    int w, h, stride, hit_stride;
};

static inline void add_cell(struct band *b, int y, int x, float a, float c)
{
    float *row = b->acc + (size_t) y * b->stride;
    row[x] += a;
    row[x + 1] += c;
    uint8_t *hit = b->hit + (size_t) y * b->hit_stride;
    hit[x >> 4] = 1;
    hit[(x + 1) >> 4] = 1;
}

// An edge that crosses the cells from x0 to before x1, `per` cell.
static inline void add_run(struct band *b, int y, int x0, int x1, float per)
{
    float *row = b->acc + (size_t) y * b->stride;
    row[x0] += per * 0.5f;
    for (int x = x0 + 1; x < x1; x++)
        row[x] += per;
    row[x1] += per * 0.5f;
    uint8_t *hit = b->hit + (size_t) y * b->hit_stride;
    for (int i = x0 >> 4; i <= x1 >> 4; i++)
        hit[i] = 1;
}

static inline void add_row(struct band *b, int y, float x0, float x1, float dy)
{
    int i0 = x0, i1 = x1;
    if (i0 == i1) {
        float part = dy * ((x0 + x1) * 0.5f - i0);
        add_cell(b, y, i0, dy - part, part);
        return;
    }
    if (x0 > x1) {
        float t = x0;
        x0 = x1;
        x1 = t;
        int k = i0;
        i0 = i1;
        i1 = k;
    }
    float per = dy / (x1 - x0);
    float first = i0 + 1 - x0;
    float area = per * first * first * 0.5f;
    add_cell(b, y, i0, area, per * first - area);
    if (i1 > i0 + 1)
        add_run(b, y, i0 + 1, i1, per);
    float last = x1 - i1;
    area = per * last * last * 0.5f;
    add_cell(b, y, i1, per * last - area, area);
}

static void add_clamped(struct band *b, int y, float x0, float x1, float dy)
{
    float w = b->w;
    float lo = lesser(x0, x1), hi = greater(x0, x1), span = hi - lo;
    if (hi <= 0) {
        add_cell(b, y, 0, dy, 0);
        return;
    }
    if (lo >= w)
        return;
    if (lo < 0) {
        float out = dy * -lo / span;
        add_cell(b, y, 0, out, 0);
        dy -= out;
        span = hi;
        lo = 0;
    }
    if (hi > w) {
        dy *= (w - lo) / span;
        hi = w;
    }
    add_row(b, y, lo, hi, dy);
}

static void add_edge(struct band *b, float x0, float y0, float x1, float y1)
{
    float dir = 1;
    if (y0 > y1) {
        float t = y0;
        y0 = y1;
        y1 = t;
        t = x0;
        x0 = x1;
        x1 = t;
        dir = -1;
    }
    if (y1 <= 0 || y0 >= b->h || y0 == y1)
        return;
    float w = b->w;
    float xmin = lesser(x0, x1), xmax = greater(x0, x1);
    bool inside = xmin >= 0 && xmax <= w;
    int row = y0;
    if (y0 >= 0 && y1 <= row + 1) {
        if (inside)
            add_row(b, row, x0, x1, dir * (y1 - y0));
        else
            add_clamped(b, row, x0, x1, dir * (y1 - y0));
        return;
    }
    float slope = (x1 - x0) / (y1 - y0);
    float from = greater(y0, 0), to = lesser(y1, b->h);
    float x = lesser(greater(x0 + (from - y0) * slope, xmin), xmax);
    for (int y = from; y < b->h && from < to; y++) {
        float next = lesser(y + 1, to);
        float nx = lesser(greater(x0 + (next - y0) * slope, xmin), xmax);
        if (inside)
            add_row(b, y, x, nx, dir * (next - from));
        else
            add_clamped(b, y, x, nx, dir * (next - from));
        x = nx;
        from = next;
    }
}

typedef float vec4 __attribute__((vector_size(16)));
typedef int32_t ivec4 __attribute__((vector_size(16)));

INLINE vec4 running_sum(vec4 v, vec4 *sum)
{
    vec4 zero = {0};
    v += __builtin_shufflevector(zero, v, 0, 4, 5, 6);
    v += __builtin_shufflevector(zero, v, 0, 1, 4, 5);
    v += *sum;
    *sum = __builtin_shufflevector(v, v, 3, 3, 3, 3);
    return v;
}

INLINE ivec4 coverage(vec4 v)
{
    vec4 one = {1, 1, 1, 1};
    vec4 a = (vec4) ((ivec4) v & 0x7fffffff);
    ivec4 big = a > one;
    a = (vec4) (((ivec4) a & ~big) | ((ivec4) one & big));
    return __builtin_convertvector(a * 255 + 0.5f, ivec4);
}

INLINE void resolve_block(uint8_t *dst, float *acc, vec4 *sum)
{
#ifdef BA_NEON
    float32x4_t at;
    memcpy(&at, sum, sizeof(at));
    neon_resolve(dst, acc, &at);
    memcpy(sum, &at, sizeof(at));
#else
    typedef uint8_t bytes16 __attribute__((vector_size(16)));
    vec4 v[4], none = {0};
    memcpy(v, acc, sizeof(v));
    ivec4 all = {0};
    for (int i = 0; i < 4; i++)
        all |= coverage(running_sum(v[i], sum)) << 8 * i;
    bytes16 out = (bytes16) all;
    out = __builtin_shufflevector(out, out, 0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15);
    memcpy(dst, &out, sizeof(out));
    for (int i = 0; i < 4; i++)
        memcpy(acc + 4 * i, &none, sizeof(none));
#endif
}

// n is a multiple of 8
INLINE void fill_bytes(uint8_t *d, uint8_t level, int n)
{
    if (n > 1024) {
        memset(d, level, n);
        return;
    }
#ifdef BA_NEON
    neon_fill(d, level, n);
#else
    typedef uint8_t bytes16 __attribute__((vector_size(16)));
    bytes16 v = (bytes16) {0} + level;
    int i = 0;
    for (; i + 64 <= n; i += 64) {
        memcpy(d + i, &v, 16);
        memcpy(d + i + 16, &v, 16);
        memcpy(d + i + 32, &v, 16);
        memcpy(d + i + 48, &v, 16);
    }
    for (; i + 16 <= n; i += 16)
        memcpy(d + i, &v, 16);
    if (i < n)
        memcpy(d + i, &v, 8);
#endif
}

INLINE int skip_blocks(const uint8_t *hit, int i, int blocks)
{
    if (++i >= blocks || hit[i])
        return i;
    const uint8_t *next = memchr(hit + i, 1, blocks - i);
    return next ? next - hit : blocks;
}

KERNEL("avx2", void, resolve_rows, (struct ba_bitmap *out, const struct band *b, int y),
       (out, b, y))
{
    int blocks = (b->w + 15) / 16;
    for (int row = 0; row < b->h; row++) {
        uint8_t *dst = out->px + (size_t) (y + row) * out->stride;
        float *acc = b->acc + (size_t) row * b->stride;
        uint8_t *hit = b->hit + (size_t) row * b->hit_stride;
        vec4 sum = {0};
        for (int i = 0; i < blocks; i++) {
            if (!hit[i]) {
                int end = skip_blocks(hit, i, blocks);
                fill_bytes(dst + 16 * i, coverage(sum)[0], 16 * (end - i));
                i = end;
                if (i == blocks)
                    break;
            }
            hit[i] = 0;
            resolve_block(dst + 16 * i, acc + 16 * i, &sum);
        }
        for (int x = b->w; x < b->w + SPILL; x++) {
            acc[x] = 0;
            hit[x >> 4] = 0;
        }
    }
}

INLINE uint8_t classify2(uint8_t *cls, const uint8_t *px, int stride, int rows)
{
#ifdef BA_NEON
    neon_classify2(cls, px, stride, rows);
#else
    uint64_t v[2], any[2] = {0}, all[2] = {~UINT64_C(0), ~UINT64_C(0)};
    for (int y = 0; y < rows; y++) {
        memcpy(v, px + (size_t) y * stride, 16);
        for (int i = 0; i < 2; i++) {
            any[i] |= v[i];
            all[i] &= v[i];
        }
    }
    for (int i = 0; i < 2; i++)
        cls[i] = (all[i] != ~UINT64_C(0) ? BLANK : 0) | (any[i] ? FULL : 0);
#endif
    return cls[0] | cls[1];
}

// Working room for resolve_lean(): of two rows of cells, 16 pixels each, the levels of the
// pixel rows and which of them have edges.
struct lean {
    uint8_t *cells;     // a row of blank ones above and below, one column on each side
    int cols;           // from one row to the next
    uint8_t *level[2], *busy[2], *around;
    int blocks;
};

INLINE void write_flat(struct ba_bitmap *out, const struct lean *l, int r)
{
    const uint8_t *mid = l->cells + (size_t) r * l->cols, *up = mid - l->cols, *down = mid + l->cols;
    const uint8_t *level = l->level[r & 1], *busy = l->busy[r & 1];
    uint8_t *restrict o = l->around;
    int blocks = l->blocks, cells = 2 * blocks, y = 8 * r, rows = out->h - y < 8 ? out->h - y : 8;
    for (int c = 0; c < cells + 2; c++)
        o[c] = up[c - 1] | mid[c - 1] | down[c - 1];
    for (int i = 0, end; i < blocks; i = end) {
        end = i + 1;
        const uint8_t *a = o + 2 * i;
        if (busy[i] || (a[0] | a[1] | a[2] | a[3]) != EDGE)
            continue;
        uint8_t *d = out->px + (size_t) y * out->stride + 16 * i;
        for (int k = 0; k < rows; k++)
            memset(d + (size_t) k * out->stride, level[k * blocks + i], 16);
    }
}

// As resolve_rows(), and tells what each 8x8 pixels hold. The flat ones with only the same
// around them are not written: the blur that follows looks at the pixels near edges only,
// and memory is slow where shapes as large as the picture lie on each other by the dozen.
KERNEL("avx2", void, resolve_lean,
       (struct ba_bitmap *out, const struct band *b, int y, const struct lean *l),
       (out, b, y, l))
{
    int blocks = l->blocks;
    for (int top = 0; top < b->h; top += 8) {
        int r = (y + top) / 8, rows = b->h - top < 8 ? b->h - top : 8;
        uint8_t *level = l->level[r & 1], *busy = l->busy[r & 1];
        uint8_t *cells = l->cells + (size_t) r * l->cols;
        memset(busy, 0, blocks);
        for (int k = 0; k < rows; k++) {
            uint8_t *dst = out->px + (size_t) (y + top + k) * out->stride;
            float *acc = b->acc + (size_t) (top + k) * b->stride;
            uint8_t *hit = b->hit + (size_t) (top + k) * b->hit_stride;
            vec4 sum = {0};
            for (int i = 0; i < blocks; i++) {
                if (!hit[i]) {
                    int end = skip_blocks(hit, i, blocks);
                    memset(level + k * blocks + i, coverage(sum)[0], end - i);
                    i = end;
                    if (i == blocks)
                        break;
                }
                hit[i] = 0;
                busy[i] |= 1 << k;
                resolve_block(dst + 16 * i, acc + 16 * i, &sum);
            }
            for (int x = b->w; x < b->w + SPILL; x++) {
                acc[x] = 0;
                hit[x >> 4] = 0;
            }
        }
        for (int i = 0; i < blocks; i++) {
            uint8_t *d = out->px + (size_t) (y + top) * out->stride + 16 * i;
            if (busy[i]) {
                for (int k = 0; k < rows; k++)
                    if (!(busy[i] >> k & 1))
                        memset(d + (size_t) k * out->stride, level[k * blocks + i], 16);
                classify2(cells + 2 * i, d, out->stride, rows);
                continue;
            }
            uint8_t any = 0, all = 255;
            for (int k = 0; k < rows; k++) {
                any |= level[k * blocks + i];
                all &= level[k * blocks + i];
            }
            cells[2 * i] = cells[2 * i + 1] = (all != 255 ? BLANK : 0) | (any ? FULL : 0);
        }
        // outside all is blank
        for (int c = out->w / 8; c < 2 * blocks; c++)
            cells[c] = 8 * c < out->w ? cells[c] | BLANK : BLANK;
        for (int c = 0; c < 2 * blocks && rows < 8; c++)
            cells[c] |= BLANK;
        if (r)
            write_flat(out, l, r - 1);
        if (y + top + rows >= out->h)
            write_flat(out, l, r);
    }
}

// Too small ones are not worth it.
static bool lean_room(struct ba_scratch *s, struct lean *l, const struct ba_bitmap *b)
{
    if (b->w < 96 || b->h < 48)
        return false;
    int rows = (b->h + 7) / 8;
    l->blocks = (b->w + 15) / 16;
    l->cols = align_up(2 * l->blocks + 2, 8) + 8;
    size_t map = (size_t) l->cols * (rows + 2), need = map + 18 * (size_t) l->blocks + l->cols;
    if (need > s->n_lean) {
        ba_aligned_free(s->lean_mem);
        s->lean_mem = alloc_aligned(need);
        s->n_lean = s->lean_mem ? need : 0;
        if (!s->lean_mem)
            return false;
    }
    memset(s->lean_mem, BLANK, map);
    l->cells = s->lean_mem + l->cols + 1;
    uint8_t *at = s->lean_mem + map;
    for (int i = 0; i < 2; i++, at += 9 * l->blocks) {
        l->level[i] = at;
        l->busy[i] = at + 8 * l->blocks;
    }
    l->around = at;
    return true;
}

static bool band_room(struct ba_scratch *s, size_t acc, size_t hit)
{
    if (acc > s->n_acc) {
        ba_aligned_free(s->acc);
        s->acc = alloc_aligned(acc * sizeof(float));
        s->n_acc = s->acc ? acc : 0;
        if (s->acc)
            memset(s->acc, 0, acc * sizeof(float));
    }
    if (hit > s->n_hit) {
        free(s->hit);
        s->hit = calloc(hit, 1);
        s->n_hit = s->hit ? hit : 0;
    }
    return s->acc && s->hit;
}

// What an edge adds to three cells next to each other, and where.
struct step {
    float v[EDGES][4];
    int32_t at[EDGES];
};

struct edges {
    float x0[EDGES], y0[EDGES], x1[EDGES], y1[EDGES];
    struct step step[2];
    int32_t hard[EDGES];
};

#define LOAD(v, from) memcpy(&(v), from, sizeof(v))
#define STORE(to, v) memcpy(to, &(v), sizeof(v))
#define LESSER(a, b) PICK((a) < (b), a, b)
#define GREATER(a, b) PICK((a) > (b), a, b)

INLINE void weigh_step(struct step *s, int i, const floats *x0, const floats *x1,
                       const floats *dy, const ints *row, ints *hard)
{
    floats zero = {0}, tiny = zero + 1e-6f;
    floats lo = LESSER(*x0, *x1), hi = GREATER(*x0, *x1);
    ints cell = __builtin_convertvector(lo, ints);
    floats at = __builtin_convertvector(cell, floats);
    floats left = at + 1 - lo, right = hi - at - 1, span = hi - lo;
    right = GREATER(right, zero);
    floats per = 0.5f / GREATER(span, tiny);
    floats bent = left * left * per, plain = left - span * 0.5f;
    floats first = PICK(right > 0, bent, plain);
    floats both = 1 - right * right * per;
    floats a = *dy * first, b = *dy * (both - first), c = *dy * (1 - both);
    cell += *row;
    STORE(s->at + i, cell);
#ifdef BA_NEON
    vst4q_f32(s->v[i], ((float32x4x4_t) {{(float32x4_t) a, (float32x4_t) b,
                                          (float32x4_t) c, (float32x4_t) zero}}));
#else
    for (int k = 0; k < LANES; k++) {
        s->v[i + k][0] = a[k];
        s->v[i + k][1] = b[k];
        s->v[i + k][2] = c[k];
        s->v[i + k][3] = 0;
    }
#endif
    *hard |= right > 1;
}

KERNEL("avx2", void, split_edges, (struct edges *restrict e, float w, float h, int stride, int n),
       (e, w, h, stride, n))
{
    floats zero = {0}, one = zero + 1, tiny = zero + 1e-6f;
    ints last = (ints) {0} + ((int32_t) h - 1);
    for (int i = n; i % LANES; i++)
        e->x0[i] = e->y0[i] = e->x1[i] = e->y1[i] = 0;
    for (int i = 0; i < n; i += LANES) {
        floats x0, y0, x1, y1;
        LOAD(x0, e->x0 + i);
        LOAD(y0, e->y0 + i);
        LOAD(x1, e->x1 + i);
        LOAD(y1, e->y1 + i);
        ints down = y0 < y1;
        floats top = PICK(down, y0, y1), bottom = PICK(down, y1, y0);
        floats xt = PICK(down, x0, x1), xb = PICK(down, x1, x0), dir = PICK(down, one, -one);
        floats xmin = LESSER(x0, x1), xmax = GREATER(x0, x1);
        ints row = __builtin_convertvector(top, ints), next = row + 1;
        floats at = __builtin_convertvector(row, floats), turn = at + 1, tall = bottom - top;
        turn = LESSER(bottom, turn);
        tall = GREATER(tall, tiny);
        floats xm = xt + (xb - xt) * ((turn - top) / tall);
        xm = GREATER(xm, xmin);
        xm = LESSER(xm, xmax);
        xm = PICK(bottom > turn, xm, xb);
        floats upper = dir * (turn - top), lower = dir * (bottom - turn);
        ints hard = ~((xmin >= 0) & (xmax <= w) & (top >= 0) & (bottom <= h) &
                      (bottom <= at + 2));
        row = (ints) PICK(row < last, row, last) * stride;
        next = (ints) PICK(next < last, next, last) * stride;
        weigh_step(&e->step[0], i, &xt, &xm, &upper, &row, &hard);
        weigh_step(&e->step[1], i, &xm, &xb, &lower, &next, &hard);
        STORE(e->hard + i, hard);
    }
}

INLINE void add_step(struct band *b, const struct step *s, int i)
{
    int at = s->at[i];
    float *cell = b->acc + at;
    vec4 v, add;
    memcpy(&v, cell, sizeof(v));
    memcpy(&add, s->v[i], sizeof(add));
    v += add;
    memcpy(cell, &v, sizeof(v));
    b->hit[at >> 4] = 1;    // rows are whole blocks
    b->hit[(at + 2) >> 4] = 1;
}

static void add_pieces(struct band *b, struct edges *e, int n)
{
    split_edges(e, b->w, b->h, b->stride, n);
    for (int i = 0; i < n; i++) {
        if (e->hard[i]) {
            add_edge(b, e->x0[i], e->y0[i], e->x1[i], e->y1[i]);
            continue;
        }
        add_step(b, &e->step[0], i);
        add_step(b, &e->step[1], i);
    }
}

// An edge inside the band that moves sideways by at most STEEP cells per row,
// some rows at a time.
KERNEL("avx2", void, add_steep, (struct band *b, const float *p, float dir), (b, p, dir))
{
    float x0 = p[0], y0 = p[1], x1 = p[2], y1 = p[3], slope = (x1 - x0) / (y1 - y0);
    int row = y0, rows = ceilf(y1) - row;
    floats zero = {0}, start = zero + x0, up = zero + y0, down = zero + y1;
    floats low = zero + lesser(x0, x1), high = zero + greater(x0, x1), at;
    ints line;
    for (int k = 0; k < LANES; k++) {
        at[k] = row + k;
        line[k] = (row + k) * b->stride;
    }
    struct step s;
    for (int i = 0; i < rows; i += LANES) {
        floats top = GREATER(at, up), next = at + 1, bottom = LESSER(next, down);
        floats xa = start + (top - y0) * slope, xb = start + (bottom - y0) * slope;
        xa = GREATER(xa, low);
        xa = LESSER(xa, high);
        xb = GREATER(xb, low);
        xb = LESSER(xb, high);
        floats dy = (bottom - top) * dir;
        ints hard = {0};
        weigh_step(&s, 0, &xa, &xb, &dy, &line, &hard);
        for (int k = 0; k < LANES && i + k < rows; k++)
            add_step(b, &s, k);
        at += LANES;
        line += LANES * b->stride;
    }
}

static bool is_steep(const struct band *b, const float *p)
{
    return p[1] >= 0 && p[3] <= b->h && lesser(p[0], p[2]) >= 0 && greater(p[0], p[2]) <= b->w &&
           fabsf(p[2] - p[0]) <= STEEP * (p[3] - p[1]);
}

static int cut_edge(struct edges *out, int n, const struct edges *e, int i, int pieces)
{
    float x = e->x0[i], y = e->y0[i], part = 1.0f / pieces;
    float dx = (e->x1[i] - x) * part, dy = (e->y1[i] - y) * part;
    for (int k = 0; k < pieces; k++) {
        out->x0[n + k] = x + k * dx;
        out->y0[n + k] = y + k * dy;
        out->x1[n + k] = x + (k + 1) * dx;
        out->y1[n + k] = y + (k + 1) * dy;
    }
    out->x1[n + pieces - 1] = e->x1[i];
    out->y1[n + pieces - 1] = e->y1[i];
    return n + pieces;
}

static void add_edges(struct band *b, struct edges *e, struct edges *cut, int n)
{
    int n_cut = 0;
    split_edges(e, b->w, b->h, b->stride, n);
    for (int i = 0; i < n; i++) {
        if (!e->hard[i]) {
            add_step(b, &e->step[0], i);
            add_step(b, &e->step[1], i);
            continue;
        }
        bool turn = e->y0[i] > e->y1[i];
        const float down[4] = {
            turn ? e->x1[i] : e->x0[i], turn ? e->y1[i] : e->y0[i],
            turn ? e->x0[i] : e->x1[i], turn ? e->y0[i] : e->y1[i],
        };
        if (is_steep(b, down)) {
            if (down[1] < down[3])
                add_steep(b, down, turn ? -1 : 1);
            continue;
        }
        float reach = greater(fabsf(e->x1[i] - e->x0[i]), fabsf(e->y1[i] - e->y0[i]));
        if (!(reach < MAX_PIECES - 1)) {
            add_edge(b, e->x0[i], e->y0[i], e->x1[i], e->y1[i]);
            continue;
        }
        if (n_cut > EDGES - MAX_PIECES) {
            add_pieces(b, cut, n_cut);
            n_cut = 0;
        }
        n_cut = cut_edge(cut, n_cut, e, i, (int) (reach * 1.01f) + 1);
    }
    add_pieces(b, cut, n_cut);
}

KERNEL("avx2", void, subtract,
       (float *restrict d, const float *restrict s, float v, int n),
       (d, s, v, n))
{
    for (int i = 0; i < n; i++)
        d[i] = s[i] - v;
}

static int drop_unseen(struct edges *e, float w, float h, int n)
{
    int kept = 0, wall = -1;
    for (int i = 0; i < n; i++) {
        float x0 = e->x0[i], y0 = e->y0[i], x1 = e->x1[i], y1 = e->y1[i];
        if ((y0 <= 0 && y1 <= 0) || (y0 >= h && y1 >= h) || (x0 >= w && x1 >= w))
            continue;
        if (x0 <= 0 && x1 <= 0) {
            x0 = x1 = 0;
            y0 = lesser(greater(y0, 0), h);
            y1 = lesser(greater(y1, 0), h);
            if (wall >= 0 && e->y1[wall] == y0) {
                e->y1[wall] = y1;
                continue;
            }
            wall = kept;
        }
        e->x0[kept] = x0;
        e->y0[kept] = y0;
        e->x1[kept] = x1;
        e->y1[kept++] = y1;
    }
    return kept;
}

KERNEL("avx2", void, extent, (const float *v, int n, float *low, float *high), (v, n, low, high))
{
    floats lo, hi, at;
    for (int k = 0; k < LANES; k++) {
        lo[k] = 1e9f;
        hi[k] = -1e9f;
    }
    int i = 0;
    for (; i + LANES <= n; i += LANES) {
        LOAD(at, v + i);
        lo = LESSER(at, lo);
        hi = GREATER(at, hi);
    }
    *low = lo[0];
    *high = hi[0];
    for (int k = 1; k < LANES; k++) {
        *low = lesser(*low, lo[k]);
        *high = greater(*high, hi[k]);
    }
    for (; i < n; i++) {
        *low = lesser(v[i], *low);
        *high = greater(v[i], *high);
    }
}

// Lowest and highest x and y of each closed line of a path.
static const float *line_bounds(struct ba_scratch *s)
{
    const struct ba_path *p = &s->path;
    if (p->n_ends > s->cap_bounds) {
        free(s->bounds);
        s->bounds = malloc(8 * sizeof(float) * p->n_ends);
        s->cap_bounds = s->bounds ? 2 * p->n_ends : 0;
    }
    if (!s->bounds)
        return NULL;
    for (int c = 0, from = 0; c < p->n_ends; from = p->end[c++]) {
        float *b = s->bounds + 4 * c;
        extent(p->x + from, p->end[c] - from, &b[0], &b[2]);
        extent(p->y + from, p->end[c] - from, &b[1], &b[3]);
    }
    return s->bounds;
}

// box: the lines' bounds if some may be outside of the band, or NULL
static void add_path(struct band *band, const struct ba_path *p, float dx, float dy, bool cut_off,
                     const float *box)
{
    struct edges e, cut;
    int n = 0;
    for (int c = 0, from = 0; c < p->n_ends; from = p->end[c++]) {
        int to = p->end[c];
        const float *b = box ? box + 4 * c : NULL;
        if (from == to || (b && (b[3] <= dy || b[1] >= dy + band->h || b[0] >= dx + band->w)))
            continue;
        float x = p->x[to - 1] - dx, y = p->y[to - 1] - dy;
        for (int i = from, some; i < to; i += some) {
            some = to - i < EDGES - n ? to - i : EDGES - n;
            subtract(e.x1 + n, p->x + i, dx, some);
            subtract(e.y1 + n, p->y + i, dy, some);
            e.x0[n] = x;
            e.y0[n] = y;
            memcpy(e.x0 + n + 1, e.x1 + n, (some - 1) * sizeof(float));
            memcpy(e.y0 + n + 1, e.y1 + n, (some - 1) * sizeof(float));
            n += some;
            x = e.x1[n - 1];
            y = e.y1[n - 1];
            if (n < EDGES)
                continue;
            if (cut_off)
                n = drop_unseen(&e, band->w, band->h, n);
            add_edges(band, &e, &cut, n);
            n = 0;
        }
    }
    if (cut_off)
        n = drop_unseen(&e, band->w, band->h, n);
    add_edges(band, &e, &cut, n);
}

void ba_path_bounds(const struct ba_path *p, float b[4])
{
    extent(p->x, p->n, &b[0], &b[2]);
    extent(p->y, p->n, &b[1], &b[3]);
}

enum lean_use { LEAN_NO, LEAN_CELLS, LEAN_MAP };

static bool raster(struct ba_scratch *s, struct ba_bitmap *b, struct ba_rect crop, enum lean_use use)
{
    float at[4];
    ba_path_bounds(&s->path, at);
    int x0 = floorf(greater(at[0], crop.x0)), y0 = floorf(greater(at[1], crop.y0));
    int x1 = ceilf(lesser(at[2], crop.x1)), y1 = ceilf(lesser(at[3], crop.y1));
    if (x0 >= x1 || y0 >= y1)
        return ba_bitmap_alloc(b, 0, 0, 0, 0);
    if (!alloc_bitmap(b, x0, y0, x1 - x0, y1 - y0, true))
        return false;
    uint8_t *flat = b->flat;    // only ba_raster_clip() makes it
    b->flat = NULL;

    struct band band = {.w = b->w, .stride = align_up(b->w + SPILL, 16)};
    band.hit_stride = band.stride / 16;
    int rows = BAND_CELLS / band.stride;
    rows = rows < 16 ? 16 : rows & ~7;
    rows = rows > b->h ? b->h : rows;
    struct lean l = {0};
    bool lean = use && lean_room(s, &l, b);
    if (lean) {
        b->cells = l.cells;
        b->cell_cols = l.cols;
    }
    if (!band_room(s, (size_t) rows * band.stride + 4, (size_t) rows * band.hit_stride)) {
        ba_bitmap_free(b);
        return false;
    }
    band.acc = s->acc;
    band.hit = s->hit;
    bool inside = at[0] >= x0 && at[1] >= y0 && at[2] <= x1 && at[3] <= y1;
    const float *box = s->path.n_ends > 1 && !(inside && rows >= b->h) ? line_bounds(s) : NULL;
    for (int y = 0; y < b->h; y += rows) {
        band.h = b->h - y < rows ? b->h - y : rows;
        bool cut_off = at[0] < x0 || at[1] < y0 + y || at[2] > x1 ||
                       at[3] > y0 + y + band.h;
        add_path(&band, &s->path, x0, y0 + y, cut_off, box);
        if (lean)
            resolve_lean(b, &band, y, &l);
        else
            resolve_rows(b, &band, y);
    }
    if (use != LEAN_MAP || !lean)
        return true;
    b->cells = NULL;
    b->flat = flat;
    b->hollow = true;
    for (int r = 0; r < (b->h + 15) / 16; r++, flat += b->flat_cols) {
        const uint8_t *a = l.cells + (size_t) 2 * r * l.cols, *d = 16 * r + 8 < b->h ? a + l.cols : a;
        for (int c = 0; c < b->flat_cols; c++)
            flat[c] = (a[2 * c] | a[2 * c + 1] | d[2 * c] | d[2 * c + 1]) - 1;
    }
    return true;
}

bool ba_raster(struct ba_scratch *s, struct ba_bitmap *b, struct ba_rect crop)
{
    return raster(s, b, crop, LEAN_NO);
}

bool ba_raster_clip(struct ba_scratch *s, struct ba_bitmap *b, struct ba_rect crop)
{
    return raster(s, b, crop, LEAN_MAP);
}

struct overlap {
    int x0, y0, x1, y1;
};

static bool intersect(struct overlap *o, const struct ba_bitmap *a,
                      const struct ba_bitmap *b, int dx, int dy)
{
    int bx = b->x + dx, by = b->y + dy;
    o->x0 = a->x > bx ? a->x : bx;
    o->y0 = a->y > by ? a->y : by;
    o->x1 = a->x + a->w < bx + b->w ? a->x + a->w : bx + b->w;
    o->y1 = a->y + a->h < by + b->h ? a->y + a->h : by + b->h;
    return o->x0 < o->x1 && o->y0 < o->y1;
}

static uint8_t *pixel(const struct ba_bitmap *b, int x, int y)
{
    return b->px + (size_t) (y - b->y) * b->stride + (x - b->x);
}

KERNEL("avx2", void, max_row, (uint8_t *restrict d, const uint8_t *restrict s, int n), (d, s, n))
{
    for (int i = 0; i < n; i++)
        d[i] = d[i] > s[i] ? d[i] : s[i];
}

KERNEL("avx2", void, cut_row, (uint8_t *restrict d, const uint8_t *restrict s, int n), (d, s, n))
{
    for (int i = 0; i < n; i++)
        d[i] = d[i] > s[i] ? d[i] - (s[i] >> 1) : 0;
}

KERNEL("avx2", void, mul_row,
       (uint8_t *restrict d, const uint8_t *restrict a, const uint8_t *restrict b, int n, uint8_t flip),
       (d, a, b, n, flip))
{
    for (int i = 0; i < n; i++)
        d[i] = (uint16_t) (a[i] * (uint8_t) (b[i] ^ flip) + 255) >> 8;
}

KERNEL("avx2", bool, row_within,
       (const uint8_t *restrict a, const uint8_t *restrict b, int n, uint8_t slack),
       (a, b, n, slack))
{
    uint8_t over = 0;
    for (int i = 0; i < n; i++) {
        uint8_t room = b[i] > 255 - slack ? 255 : b[i] + slack;
        over |= a[i] > room;
    }
    return !over;
}

bool ba_bitmap_within(const struct ba_bitmap *a, const struct ba_bitmap *b, int slack)
{
    if (!a->px)
        return true;
    ba_bitmap_fill(a);
    ba_bitmap_fill(b);
    if (!b->px || a->x < b->x || a->y < b->y || a->x + a->w > b->x + b->w ||
        a->y + a->h > b->y + b->h)
        return false;
    for (int y = a->y; y < a->y + a->h; y++) {
        if (!row_within(pixel(a, a->x, y), pixel(b, a->x, y), a->w, slack))
            return false;
    }
    return true;
}

void ba_bitmap_max(struct ba_bitmap *dst, const struct ba_bitmap *src)
{
    struct overlap o;
    if (!dst->px || !src->px || !intersect(&o, dst, src, 0, 0))
        return;
    ba_bitmap_fill(dst);
    ba_bitmap_fill(src);
    for (int y = o.y0; y < o.y1; y++)
        max_row(pixel(dst, o.x0, y), pixel(src, o.x0, y), o.x1 - o.x0);
    dst->flat = NULL;
}

void ba_bitmap_cut(struct ba_bitmap *dst, const struct ba_bitmap *hole)
{
    struct overlap o;
    if (!dst->px || !hole->px || !intersect(&o, dst, hole, 0, 0))
        return;
    ba_bitmap_fill(dst);
    ba_bitmap_fill(hole);
    for (int y = o.y0; y < o.y1; y++)
        cut_row(pixel(dst, o.x0, y), pixel(hole, o.x0, y), o.x1 - o.x0);
    // what was blank still is
    int blocks = dst->flat ? dst->flat_cols * ((dst->h + 15) / 16) : 0;
    for (int i = 0; i < blocks; i++)
        dst->flat[i] = dst->flat[i] ? 2 : 0;
}

bool ba_bitmap_mul(struct ba_bitmap *out, const struct ba_bitmap *a,
                   const struct ba_bitmap *clip, int dx, int dy, bool inverse)
{
    struct overlap o = {0};
    bool hit = a->px && clip->px && intersect(&o, a, clip, dx, dy);
    ba_bitmap_fill(a);
    if (inverse) {
        if (!ba_bitmap_alloc(out, a->x, a->y, a->w, a->h))
            return false;
        if (a->px)
            memcpy(out->px, a->px, (size_t) a->stride * a->h);
    } else if (!ba_bitmap_alloc(out, o.x0, o.y0, hit ? o.x1 - o.x0 : 0, o.y1 - o.y0)) {
        return false;
    }
    // the clip is flat nearly everywhere, and may be hollow there
    for (int y = o.y0, y1; hit && y < o.y1; y = y1) {
        int cy = y - dy - clip->y, cx = -dx - clip->x;
        y1 = y + 16 - cy % 16 < o.y1 && clip->flat ? y + 16 - cy % 16 : o.y1;
        const uint8_t *map = clip->flat ? clip->flat + (size_t) (cy / 16) * clip->flat_cols : NULL;
        for (int x = o.x0, x1; x < o.x1; x = x1) {
            int c = (x + cx) / 16, cls = map ? map[c] : 2;
            while (map && 16 * c - cx < o.x1 && map[c] == cls)
                c++;
            x1 = map && 16 * c - cx < o.x1 ? 16 * c - cx : o.x1;
            bool all = cls == !inverse;
            if (cls < 2 && all && inverse)
                continue;               // already there
            for (int k = y; k < y1; k++) {
                if (cls == 2)
                    mul_row(pixel(out, x, k), pixel(a, x, k), pixel(clip, x - dx, k - dy), x1 - x,
                            inverse ? 255 : 0);
                else if (all)
                    memcpy(pixel(out, x, k), pixel(a, x, k), x1 - x);
                else
                    memset(pixel(out, x, k), 0, x1 - x);
            }
        }
    }
    return true;
}

bool ba_bitmap_shift(struct ba_bitmap *out, const struct ba_bitmap *src, double dx, double dy)
{
    ba_bitmap_fill(src);
    int ix = ba_floor(dx), iy = ba_floor(dy);
    int fx = ba_lrint((dx - ix) * 128), fy = ba_lrint((dy - iy) * 128);
    if (!ba_bitmap_alloc(out, src->x + ix, src->y + iy, src->px ? src->w + 1 : 0, src->h + 1))
        return false;
    int w00 = (128 - fx) * (128 - fy), w10 = fx * (128 - fy);
    int w01 = (128 - fx) * fy, w11 = fx * fy;
    for (int y = 0; y < out->h; y++) {
        const uint8_t *cur = y < src->h ? src->px + (size_t) y * src->stride : NULL;
        const uint8_t *up = y ? src->px + (size_t) (y - 1) * src->stride : NULL;
        uint8_t *d = out->px + (size_t) y * out->stride;
        for (int x = 0; x < out->w; x++) {
            int a = cur && x < src->w ? cur[x] : 0, b = cur && x ? cur[x - 1] : 0;
            int c = up && x < src->w ? up[x] : 0, e = up && x ? up[x - 1] : 0;
            d[x] = (a * w00 + b * w10 + c * w01 + e * w11 + 8192) >> 14;
        }
    }
    return true;
}

static bool plane_size(struct ba_plane *p, int w, int h)
{
    p->w = w;
    p->h = h;
    p->stride = align_up(w, 32) + 64;
    size_t need = (size_t) p->stride * h;
    if (need > p->size) {
        ba_aligned_free(p->px);
        p->px = alloc_aligned(need * 2);
        p->size = p->px ? need : 0;
    }
    return p->px;
}

static uint16_t *plane_row(const struct ba_plane *p, int y)
{
    return p->px + (size_t) y * p->stride + 32;
}

INLINE void widen(uint16_t *restrict d, const uint8_t *restrict s, int n)
{
    for (int i = 0; i < n; i++)
        d[i] = s[i] << 6;
}

INLINE void narrow(uint8_t *restrict d, const uint16_t *restrict s, int n)
{
    for (int i = 0; i < n; i++) {
        uint16_t v = (uint16_t) (s[i] + 32) >> 6;
        d[i] = v > 255 ? 255 : v;
    }
}

INLINE void lerp3(uint16_t *restrict d, const uint16_t *near, const uint16_t *far, int n)
{
    for (int i = 0; i < n; i++)
        d[i] = (uint16_t) (3 * near[i] + far[i] + 2) >> 2;
}

INLINE void tri(uint16_t *restrict d, const uint16_t *a, const uint16_t *b,
                const uint16_t *c, int n)
{
    for (int i = 0; i < n; i++)
        d[i] = (uint16_t) (a[i] + 2 * b[i] + c[i] + 2) >> 2;
}

INLINE void grow_row(uint16_t *restrict d, const uint16_t *restrict s, int n)
{
    for (int i = 0; i < n; i++) {
        d[2 * i] = (uint16_t) (3 * s[i] + s[i - 1] + 2) >> 2;
        d[2 * i + 1] = (uint16_t) (3 * s[i] + s[i + 1] + 2) >> 2;
    }
}

INLINE uint16_t weigh_one(uint16_t v, int16_t w)
{
    return (((int32_t) (int16_t) v * w >> 14) + 1) >> 1;
}

// Levels are below 1 << 14, so two of them fit in 15 bits. The weights add up to 1 << 15.
INLINE void weigh(uint16_t *restrict d, const uint16_t *const *at, const int16_t *w, int r, int n)
{
    n = align_up(n, 32);
#ifdef BA_NEON
    neon_weigh(d, at, w, r, n);
#else
    const uint16_t *restrict c = at[0];
    for (int i = 0; i < n; i++)
        d[i] = weigh_one(c[i], w[0]);
    for (int t = 1; t <= r; t++) {
        const uint16_t *restrict a = at[-t], *restrict b = at[t];
        for (int i = 0; i < n; i++)
            d[i] += weigh_one(a[i] + b[i], w[t]);
    }
#endif
}

static void clear_edges(const struct ba_plane *p)
{
    for (int y = 0; y < p->h; y++) {
        memset(plane_row(p, y) - 32, 0, 64);
        memset(plane_row(p, y) + p->w, 0, 2 * (p->stride - 32 - p->w));
    }
}

// exp(-i * i / (2 * var)) for 0 to n, each from the one before.
static void bell(double *g, int n, double var)
{
    double q = exp(-1 / (2 * var)), step = q, twice = q * q;
    g[0] = 1;
    for (int i = 1; i <= n; i++, step *= twice)
        g[i] = g[i - 1] * step;
}

static int make_kernel(int16_t *w, double var)
{
    int r = ceil(3 * sqrt(var));
    double g[32], sum = 1;
    r = r < 1 ? 1 : r > 30 ? 30 : r;
    bell(g, r, var);
    for (int i = 1; i <= r; i++)
        sum += 2 * g[i];
    int mid = 1 << 15;
    for (int i = 1; i <= r; i++) {
        w[i] = ba_lrint(g[i] / sum * (1 << 15));
        mid -= 2 * w[i];
    }
    w[0] = mid < INT16_MAX ? mid : INT16_MAX;
    return r;
}

struct blur {
    struct ba_scratch *s;
    struct ba_plane *p, *q;
};

static bool next_plane(struct blur *b, int w, int h)
{
    if (!plane_size(b->q, w, h))
        return false;
    clear_edges(b->p);
    if (b->s->n_blank < (size_t) b->p->stride) {
        free(b->s->blank);
        b->s->blank = calloc(b->p->stride, 2);
        b->s->n_blank = b->s->blank ? b->p->stride : 0;
    }
    return b->s->blank;
}

static const uint16_t *row_or_blank(const struct blur *b, int y)
{
    return y < 0 || y >= b->p->h ? b->s->blank + 32 : plane_row(b->p, y);
}

static void swap_planes(struct blur *b)
{
    struct ba_plane *t = b->p;
    b->p = b->q;
    b->q = t;
}

KERNEL("avx2", bool, grow_across, (struct blur *b), (b))
{
    int w = b->p->w, h = b->p->h;
    if (!next_plane(b, w * 2, h))
        return false;
    for (int y = 0; y < h; y++)
        grow_row(plane_row(b->q, y), plane_row(b->p, y), w);
    swap_planes(b);
    return true;
}

KERNEL("avx2", bool, grow_down, (struct blur *b), (b))
{
    int w = b->p->w, h = b->p->h;
    if (!next_plane(b, w, h * 2))
        return false;
    for (int y = 0; y < 2 * h; y++)
        lerp3(plane_row(b->q, y), plane_row(b->p, y / 2),
              row_or_blank(b, y & 1 ? y / 2 + 1 : y / 2 - 1), w);
    swap_planes(b);
    return true;
}

#define PATCH 32
#define UNEVEN 0xffff

INLINE void find_flat(uint16_t *restrict out, const uint16_t *restrict s, int w)
{
    for (int x = 0; x < w; x += PATCH) {
        int from = x - 1, n = (w - x < PATCH ? w - x : PATCH) + 2;
        uint16_t odd = 0, v = s[x];
        for (int i = 0; i < n; i++)
            odd |= s[from + i] ^ v;
        *out++ = odd ? UNEVEN : v;
    }
}

INLINE uint16_t toward(uint16_t near, uint16_t far)
{
    return (uint16_t) (3 * near + far + 2) >> 2;
}

INLINE uint8_t level_of(uint16_t v)
{
    v = (uint16_t) (v + 32) >> 6;
    return v > 255 ? 255 : v;
}

INLINE void grow_patch(uint8_t *restrict d, const uint16_t *restrict near,
                       const uint16_t *restrict far)
{
    for (int i = 0; i < PATCH; i++) {
        uint16_t left = toward(near[i - 1], far[i - 1]), mid = toward(near[i], far[i]);
        uint16_t right = toward(near[i + 1], far[i + 1]);
        d[2 * i] = level_of(toward(mid, left));
        d[2 * i + 1] = level_of(toward(mid, right));
    }
}

KERNEL("avx2", bool, grow_out, (struct blur *b, struct ba_bitmap *out), (b, out))
{
    int w = b->p->w, h = b->p->h, patches = (w + PATCH - 1) / PATCH;
    if (!next_plane(b, 4 * patches, 1))
        return false;
    uint16_t *flat[3];
    for (int i = 0; i < 3; i++)
        flat[i] = b->q->px + i * patches;
    memset(flat[0], 0, patches * sizeof(uint16_t));
    find_flat(flat[1], plane_row(b->p, 0), w);
    for (int y = 0; y < h; y++) {
        const uint16_t *cur = plane_row(b->p, y);
        const uint16_t *above = row_or_blank(b, y - 1), *below = row_or_blank(b, y + 1);
        uint8_t *d = out->px + (size_t) 2 * y * out->stride;
        find_flat(flat[2], below, w);
        for (int i = 0; i < patches; i++) {
            int x = i * PATCH;
            uint16_t v = flat[1][i];
            if (v != UNEVEN && v == flat[0][i] && v == flat[2][i]) {
                uint16_t level = (v + 32) >> 6;
                level = level > 255 ? 255 : level;
                memset(d + 2 * x, level, 2 * PATCH);
                memset(d + out->stride + 2 * x, level, 2 * PATCH);
                continue;
            }
            grow_patch(d + 2 * x, cur + x, above + x);
            grow_patch(d + out->stride + 2 * x, cur + x, below + x);
        }
        uint16_t *first = flat[0];
        flat[0] = flat[1];
        flat[1] = flat[2];
        flat[2] = first;
    }
    return true;
}

struct kernel {
    int16_t w[36];
    int r;
};

struct image {
    const struct ba_bitmap *b;
    int x, y, w, h;
};

#define LANE 32
#define BLOCK 32
#define MIXED -1
#define REPEAT -2
#define STRIP 512
#define ROW (STRIP + 128)
#define RING 64
#define TRACK_FROM 16384

struct strip {
    const struct blur *b;
    const struct image *in;
    const struct kernel *kx, *ky;
    struct ba_bitmap *out;
    uint16_t *ring, *line;
    int x, n, w, h, blocks;
    bool track;
    int runs[STRIP / BLOCK];
    int flat[STRIP / BLOCK + 2], calm[STRIP / BLOCK];
};

static uint16_t *ring_row(const struct strip *s, int y)
{
    return s->ring + (size_t) (y & (RING - 1)) * ROW;
}

INLINE bool same_bytes(const uint8_t *restrict a, const uint8_t *restrict b, int n)
{
#ifdef BA_NEON
    if (n == BLOCK)
        return neon_same32(a, b);
#endif
    uint8_t odd = 0;
    for (int i = 0; i < n; i++)
        odd |= a[i] ^ b[i];
    return !odd;
}

INLINE int level_in(const uint8_t *restrict px, int n)
{
#ifdef BA_NEON
    if (n == BLOCK)
        return neon_level32(px) ? px[0] : MIXED;
#endif
    uint8_t first = px[0], odd = 0;
    for (int i = 0; i < n; i++)
        odd |= px[i] ^ first;
    return odd ? MIXED : first;
}

// Which blocks of a row have one level, and which repeat the row above.
INLINE void look_at_row(struct strip *s, int y, bool *same, int blocks)
{
    const struct ba_bitmap *b = s->in->b;
    int row = y - s->in->y, left = s->in->x - s->x;
    const uint8_t *px = row >= 0 && row < b->h ? b->px + (size_t) row * b->stride : NULL;
    const uint8_t *above = row > 0 && row <= b->h ? b->px + (size_t) (row - 1) * b->stride : NULL;
    for (int i = 0; i < blocks; i++) {
        int start = (i - 1) * BLOCK - left, end = start + BLOCK, was = s->flat[i], now = 0;
        int from = start > 0 ? start : 0, to = end < b->w ? end : b->w;
        if (px && from < to) {
            now = from == start && to == end ? level_in(px + from, BLOCK) :
                                               level_in(px + from, to - from);
            if (to - from < BLOCK && now)
                now = MIXED;
        }
        s->flat[i] = now;
        same[i] = y && was == now;
        if (same[i] && now == MIXED)
            same[i] = above && (from == start && to == end ?
                                same_bytes(px + from, above + from, BLOCK) :
                                same_bytes(px + from, above + from, to - from));
    }
}

INLINE const uint16_t *source_row(const struct strip *s, int y)
{
    const struct ba_bitmap *b = s->in->b;
    uint16_t *line = s->line + 32;
    int row = y - s->in->y, left = s->in->x - s->x, end = s->n + 32;
    if (row < 0 || row >= b->h) {
        memset(line - 32, 0, 2 * (end + 32));
        return line;
    }
    int from = left > -32 ? left : -32, to = left + b->w < end ? left + b->w : end;
    if (from >= to) {
        memset(line - 32, 0, 2 * (end + 32));
        return line;
    }
    memset(line - 32, 0, 2 * (from + 32));
    widen(line + from, b->px + (size_t) row * b->stride + from - left, to - from);
    memset(line + to, 0, 2 * (end - to));
    return line;
}

INLINE void across(const struct strip *s, uint16_t *d, const uint16_t *line, int from, int n)
{
    const uint16_t *at[61];
    int r = s->kx->r;
    line += from;
    if (!r) {
        memcpy(d + from, line, 2 * n);
        return;
    }
    if (s->track && !memcmp(line - r, line - r + 1, 2 * (n + 2 * r - 1))) {
        for (int i = 0; i < n; i++)
            d[from + i] = line[0];
        return;
    }
    for (int t = -r; t <= r; t++)
        at[r + t] = line + t;
    weigh(d + from, at + r, s->kx->w, r, n);
}

INLINE void down(const struct strip *s, int y, int from, int n, bool still)
{
    uint16_t sum[STRIP];
    const uint16_t *at[61], *v = ring_row(s, y) + from;
    int r = s->ky->r;
    if (r && !still) {
        for (int t = -r; t <= r; t++)
            at[r + t] = y + t < 0 || y + t >= s->h ? s->b->s->blank : ring_row(s, y + t) + from;
        weigh(sum, at + r, s->ky->w, r, n);
        v = sum;
    }
    if (s->out)
#ifdef BA_NEON
        neon_narrow(s->out->px + (size_t) y * s->out->stride + s->x + from, v, align_up(n, LANE));
#else
        narrow(s->out->px + (size_t) y * s->out->stride + s->x + from, v, align_up(n, LANE));
#endif
    else
        memcpy(plane_row(s->b->p, y) + s->x + from, v, 2 * n);
}

INLINE void fill(uint16_t *restrict d, uint16_t v, int n)
{
    n = align_up(n, LANE);
    for (int i = 0; i < n; i++)
        d[i] = v;
}

INLINE int run_end(const int *how, int i, int blocks)
{
    int end = i + 1;
    while (end < blocks && how[end] == how[i])
        end++;
    return end;
}

INLINE int span(const struct strip *s, int from, int to)
{
    return (to * BLOCK < s->n ? to * BLOCK : s->n) - from * BLOCK;
}

INLINE void filter_row(struct strip *s, int y)
{
    uint16_t *d = ring_row(s, y);
    if (!s->track) {
        across(s, d, source_row(s, y), 0, s->n);
        return;
    }
    bool same[STRIP / BLOCK + 2];
    int how[STRIP / BLOCK], moved = 0;
    look_at_row(s, y, same, s->blocks + 2);
    for (int i = 0; i < s->blocks; i++) {
        const int *flat = &s->flat[i];
        same[i] = same[i] && same[i + 1] && same[i + 2];
        s->runs[i] = same[i] ? s->runs[i] + 1 : 1;
        bool even = flat[1] != MIXED && flat[0] == flat[1] && flat[2] == flat[1];
        s->calm[i] = !even ? 0 : same[i] || (!y && !flat[1]) ? s->calm[i] + 1 : 1;
        how[i] = even ? flat[1] : same[i] ? REPEAT : MIXED;
        moved += how[i] == MIXED;
    }
    const uint16_t *line = moved ? source_row(s, y) : NULL;
    for (int i = 0, end; i < s->blocks; i = end) {
        end = run_end(how, i, s->blocks);
        int from = i * BLOCK, n = span(s, i, end);
        if (how[i] == MIXED)
            across(s, d, line, from, n);
        else if (how[i] == REPEAT)
            memcpy(d + from, ring_row(s, y - 1) + from, 2 * n);
        else
            fill(d + from, how[i] << 6, n);
    }
}

INLINE void finish_row(const struct strip *s, int y)
{
    int r = s->ky->r;
    if (!s->track) {
        down(s, y, 0, s->n, false);
        return;
    }
    int how[STRIP / BLOCK];
    bool inside = y >= r && y + r < s->h;
    for (int i = 0; i < s->blocks; i++) {
        how[i] = s->calm[i] > 2 * r ? s->flat[i + 1] :
                 inside && s->runs[i] > 2 * r ? REPEAT : MIXED;
    }
    for (int i = 0, end; i < s->blocks; i = end) {
        end = run_end(how, i, s->blocks);
        int from = i * BLOCK, n = span(s, i, end);
        if (how[i] < 0)
            down(s, y, from, n, how[i] == REPEAT);
        else if (s->out)
            memset(s->out->px + (size_t) y * s->out->stride + s->x + from, how[i], n);
        else
            fill(plane_row(s->b->p, y) + s->x + from, how[i] << 6, n);
    }
}

// Below the image all is blank.
INLINE void pass_end(struct strip *s)
{
    for (int i = 0; i < s->blocks; i++) {
        s->runs[i] = 0;
        s->calm[i] = s->calm[i] && !s->flat[i + 1] ? s->calm[i] + 1 : 0;
    }
}

KERNEL("avx2", void, filter_strip, (struct strip *s), (s))
{
    int r = s->ky->r;
    memset(s->flat, 0, sizeof(s->flat));
    for (int i = 0; i < s->blocks; i++)
        s->calm[i] = r;
    for (int y = 0; y < s->h + r; y++) {
        if (y < s->h)
            filter_row(s, y);
        else if (s->track)
            pass_end(s);
        if (y >= r)
            finish_row(s, y - r);
    }
}

static bool convolve(struct blur *b, const struct image *in, double var_x, double var_y,
                     struct ba_bitmap *out)
{
    struct kernel kx = {0}, ky = {0};
    kx.r = var_x >= 1e-3 ? make_kernel(kx.w, var_x) : 0;
    ky.r = var_y >= 1e-3 ? make_kernel(ky.w, var_y) : 0;
    int w = in->w, h = in->h;
    struct ba_scratch *s = b->s;
    if (!s->ring)
        s->ring = alloc_aligned((RING + 1) * ROW * sizeof(*s->ring));
    if (s->n_blank < ROW) {
        free(s->blank);
        s->blank = calloc(ROW, 2);
        s->n_blank = s->blank ? ROW : 0;
    }
    if (!s->ring || !s->blank || (!out && !plane_size(b->p, w, h)))
        return false;
    struct strip strip = {
        .b = b, .in = in, .kx = &kx, .ky = &ky, .out = out,
        .ring = s->ring, .line = s->ring + RING * ROW,
        .w = w, .h = h, .track = (size_t) w * h >= TRACK_FROM,
    };
    for (; strip.x < w; strip.x += STRIP) {
        strip.n = align_up(w - strip.x < STRIP ? w - strip.x : STRIP, LANE);
        strip.blocks = (strip.n + BLOCK - 1) / BLOCK;
        filter_strip(&strip);
    }
    return true;
}

KERNEL("avx2", void, store, (struct ba_bitmap *out, const struct ba_plane *p), (out, p))
{
    for (int y = 0; y < out->h; y++)
        narrow(out->px + (size_t) y * out->stride, plane_row(p, y), out->w);
}

KERNEL("avx2", bool, soften, (struct blur *b), (b))
{
    int w = b->p->w, h = b->p->h;
    if (!next_plane(b, w, h))
        return false;
    for (int y = 0; y < h; y++)
        tri(plane_row(b->q, y), row_or_blank(b, y - 1), plane_row(b->p, y),
            row_or_blank(b, y + 1), w);
    clear_edges(b->q);
    for (int y = 0; y < h; y++) {
        const uint16_t *s = plane_row(b->q, y);
        tri(plane_row(b->p, y), s - 1, s, s + 1, w);
    }
    return true;
}

static int pick_level(double *var)
{
    int level = 0;
    while (level < 10 && *var >= BLUR_KEEP * (1 << 2 * (level + 1)))
        level++;
    double scale = 1 << 2 * level;
    *var = (*var - (scale - 1) / 3) / scale;
    return level;
}

static void aim_quad(struct ba_soft *s, double var_x, double var_y)
{
    int level = s->level_x > 2 ? s->level_x : 2;
    if (s->passes || var_x < QUAD_FROM || var_y < QUAD_FROM ||
        level != (s->level_y > 2 ? s->level_y : 2))
        return;
    double scale = 1 << 2 * level;
    // of pixels of that size, of each doubling and of the last step
    double own = (scale - 1) / 12 + (scale - 16) / 4 + 2.5;
    s->quad = true;
    s->level_x = s->level_y = level;
    s->var_x = fmax(var_x - own, 0) / scale;
    s->var_y = fmax(var_y - own, 0) / scale;
}

struct ba_soft ba_soft(double var_x,
 double var_y, int be, bool brief)
{
    struct ba_soft s = {.passes = be > 4 ? 0 : be};
    if (be > 4) {
        var_x += be * 0.5;
        var_y += be * 0.5;
    }
    s.on = var_x >= 1e-3 || var_y >= 1e-3 || be;
    double full_x = var_x, full_y = var_y;
    s.level_x = pick_level(&var_x);
    s.level_y = pick_level(&var_y);
    double half = brief ? HALF_BRIEF : HALF_FROM;
    if (!be && !s.level_x && !s.level_y && var_x >= half && var_y >= half) {
        s.level_x = s.level_y = 1;
        var_x = fmax(var_x - 1, 0) / 4;
        var_y = fmax(var_y - 1, 0) / 4;
    }
    s.var_x = var_x;
    s.var_y = var_y;
    aim_quad(&s, full_x, full_y);
    return s;
}

KERNEL("avx2", void, scale_by, (float *v, float k, int n), (v, k, n))
{
    for (int i = 0; i < n; i++)
        v[i] *= k;
}

struct ba_rect ba_soft_crop(struct ba_rect crop, const struct ba_soft *soft)
{
    int lx = soft->level_x, ly = soft->level_y;
    return (struct ba_rect) {
        crop.x0 >> lx, crop.y0 >> ly,
        (crop.x1 + (1 << lx) - 1) >> lx, (crop.y1 + (1 << ly) - 1) >> ly,
    };
}

static bool by_cells(const struct ba_soft *soft, bool small);

bool ba_raster_soft(struct ba_scratch *s, struct ba_bitmap *b, struct ba_rect crop,
                    const struct ba_soft *soft)
{
    int lx = soft->level_x, ly = soft->level_y;
    if (lx)
        scale_by(s->path.x, 1.0f / (1 << lx), s->path.n);
    if (ly)
        scale_by(s->path.y, 1.0f / (1 << ly), s->path.n);
    return raster(s, b, ba_soft_crop(crop, soft), s->lean && by_cells(soft, s->small) ? LEAN_CELLS : LEAN_NO);
}

/*
 * Blurs that need no scaling, cell by cell.
 *
 * Big shapes are flat nearly everywhere, and a pixel with only 0 or only 255
 * around it keeps its value. So only the 8x8 cells near an edge are filtered.
 */
#define CELL 8
#define CELL_TAPS 4

struct taps {
    uint8_t w[CELL_TAPS + 1];
    int r;
};

// As few taps as change no pixel by more than 2 of 255.
static bool make_taps(struct taps *k, double var)
{
    *k = (struct taps) {0};
    if (var < 1e-3)
        return true;
    double g[21], sum = 0, left = 0;
    bell(g, 20, var);
    for (int i = 20; i >= 0; i--)
        sum += i ? 2 * g[i] : g[i];
    int r = 20;
    while (r > 0 && left + g[r] <= sum / 128)
        left += g[r--];
    if (r > CELL_TAPS)
        return false;
    int total = 0;
    for (int i = 1; i <= r; i++) {
        k->w[i] = ba_lrint(256 * g[i] / (sum - 2 * left));
        total += k->w[i];
    }
    k->w[0] = r ? 256 - 2 * total : 0;
    k->r = r;
    return true;
}

#ifndef BA_NEON
// Written out, as the compiler makes mostly shuffles of the plain loops.
typedef uint8_t narrow16 __attribute__((vector_size(16)));
typedef uint16_t wide16 __attribute__((vector_size(32)));

INLINE wide16 load16(const uint8_t *s)
{
    narrow16 v;
    memcpy(&v, s, sizeof(v));
    return __builtin_convertvector(v, wide16);
}

INLINE void store16(uint8_t *d, wide16 v)
{
    narrow16 out = __builtin_convertvector(v, narrow16);
    memcpy(d, &out, sizeof(out));
}
#endif

INLINE void weigh8(uint8_t *restrict d, const uint8_t *restrict s, ptrdiff_t step,
                   const uint8_t *w, int r, int n)
{
#ifdef BA_NEON
    neon_weigh8(d, s, step, w, r, n);
#else
    for (int i = 0; i < n; i += 16) {
        const uint8_t *c = s + r * step + i;
        wide16 sum = load16(c) * (uint16_t) w[0] + 128;
        for (int t = 1; t <= r; t++) {
            wide16 pair = load16(c - t * step) + load16(c + t * step);
            sum += ((pair + (uint16_t) (t & 1)) >> 1) * (uint16_t) (2 * w[t]);
        }
        store16(d + i, sum >> 8);
    }
#endif
}

INLINE void weigh_line(uint8_t *restrict d, const uint8_t *restrict s, ptrdiff_t step,
                       const struct taps *k, int n)
{
    switch (k->r) {
    case 0: memcpy(d, s, n); break;
    case 1: weigh8(d, s, step, k->w, 1, n); break;
    case 2: weigh8(d, s, step, k->w, 2, n); break;
    case 3: weigh8(d, s, step, k->w, 3, n); break;
    case 4: weigh8(d, s, step, k->w, 4, n); break;
    }
}

INLINE void classify8(uint8_t *cls, const uint8_t *px, ptrdiff_t stride, int rows)
{
#ifdef BA_NEON
    neon_classify(cls, px, stride, rows);
#else
    uint64_t any[8] = {0}, all[8];
    memset(all, 255, sizeof(all));
    for (int y = 0; y < rows; y++) {
        uint64_t v[8];
        memcpy(v, px + y * stride, sizeof(v));
        for (int i = 0; i < 8; i++) {
            any[i] |= v[i];
            all[i] &= v[i];
        }
    }
    for (int i = 0; i < 8; i++)
        cls[i] = (all[i] != ~UINT64_C(0) ? BLANK : 0) | (any[i] ? FULL : 0);
#endif
}

// What a row of cells holds. Outside the bitmap all is blank.
INLINE void classify_row(uint8_t *restrict cls, const struct ba_bitmap *b, int row, int cols)
{
    int y = row * CELL, used = (b->w + CELL - 1) / CELL, end = align_up(used, 8);
    if (y >= b->h) {
        memset(cls, BLANK, cols);
        return;
    }
    int rows = b->h - y < CELL ? b->h - y : CELL;
    if (b->cells)
        memcpy(cls, b->cells + (size_t) row * b->cell_cols, used);
    for (int c = 0; c < used && !b->cells; c += 8)
        classify8(cls + c, b->px + (size_t) y * b->stride + c * CELL, b->stride, rows);
    if (b->w % CELL)
        cls[used - 1] |= BLANK;
    if (rows < CELL) {
        for (int c = 0; c < used; c++)
            cls[c] |= BLANK;
    }
    memset(cls + used, BLANK, (end > cols ? end : cols) - used);
}

INLINE int cells_end(const uint8_t *act, int c, int cols)
{
    uint64_t v, same = act[c] * UINT64_C(0x0101010101010101);
    int end = c + 1;
    while (end + 8 <= cols && (memcpy(&v, act + end, 8), v == same))
        end += 8;
    while (end < cols && act[end] == act[c])
        end++;
    return end;
}

INLINE void fill_cells(uint8_t *restrict d, int stride, int rows, int n, uint8_t level)
{
    for (int y = 0; y < rows; y++)
        fill_bytes(d + (size_t) y * stride, level, n);
}

struct cells {
    const struct ba_bitmap *in;
    struct ba_bitmap *out;
    struct taps kx, ky;
    uint8_t *line, *rows;
    size_t row_size;
    uint8_t *map;       // classes of the cells of `out`, or NULL
    int map_cols;
};

// n pixels from x0 on, of the rows y0 to y1. Pixel (x, y) reads the input
// from (x - 2 * kx.r, y - 2 * ky.r) to (x, y).
INLINE void filter_cells(const struct cells *s, int x0, int n, int y0, int y1)
{
    const struct ba_bitmap *in = s->in;
    int rx = s->kx.r, ry = s->ky.r, left = x0 - 2 * rx, top = y0 - 2 * ry;
    int from = left > 0 ? left : 0, to = x0 + n < in->w ? x0 + n : in->w;
    int len = to > from ? to - from : 0;
    uint8_t *line = s->line, *d = s->out->px + (size_t) y0 * s->out->stride + x0;
    const uint8_t *src = in->px + (ptrdiff_t) top * in->stride + from;
    ptrdiff_t step = in->stride;
    if (len && (top < 0 || y1 > in->h)) {
        for (int y = top; y < y1; y++, src += step) {
            uint8_t *row = s->rows + (y - top) * s->row_size;
            if (y < 0 || y >= in->h)
                memset(row, 0, align_up(len, 16));
            else
                memcpy(row, src, len);
        }
        src = s->rows;
        step = s->row_size;
    }
    memset(line, 0, from - left);
    for (int y = y0; y < y1; y++, src += step, d += s->out->stride) {
        if (len)
            weigh_line(line + from - left, src, step, &s->ky, align_up(len, 16));
        if (x0 + n > from + len)
            memset(line + from - left + len, 0, x0 + n - from - len);
        weigh_line(d, line, 1, &s->kx, align_up(n, 16));
    }
}

KERNEL("avx2", void, blur_rows, (const struct cells *s, uint8_t *mem, int size), (s, mem, size))
{
    struct ba_bitmap *out = s->out;
    int cols = (out->w + CELL - 1) / CELL;
    // with a blank cell to the left of each row
    uint8_t *now = mem + 1, *above = now + size, *act = above + size;
    memset(mem, BLANK, 3 * (size_t) size);
    for (int y0 = 0; y0 < out->h; y0 += CELL) {
        uint8_t *swap = above;
        above = now;
        now = swap;
        classify_row(now, s->in, y0 / CELL, cols);
        for (int c = 0; c < cols; c++)
            act[c] = now[c] | now[c - 1] | above[c] | above[c - 1];
        if (s->map)
            memcpy(s->map + (size_t) (y0 / CELL) * s->map_cols, act, cols);
        act[cols] = act[cols - 1];
        uint8_t *restrict map = out->flat + (size_t) (y0 / 16) * out->flat_cols;
        if (y0 % 16 == 0)
            memset(map, 0, out->flat_cols);
        for (int c = 0; c < out->flat_cols; c++)
            map[c] |= act[2 * c] | act[2 * c + 1];
        if (y0 % 16 || y0 + CELL >= out->h) {
            for (int c = 0; c < out->flat_cols; c++)
                map[c] -= map[c] > 0;
        }
        int y1 = y0 + CELL < out->h ? y0 + CELL : out->h;
        uint8_t *d = out->px + (size_t) y0 * out->stride;
        for (int c = 0, end; c < cols; c = end) {
            end = cells_end(act, c, cols);
            if (act[c] != EDGE) {
                uint8_t level = act[c] == FULL ? 255 : 0;
                if (end - c == cols)
                    memset(d, level, (size_t) (y1 - y0) * out->stride);
                else
                    fill_cells(d + c * CELL, out->stride, y1 - y0, (end - c) * CELL, level);
                continue;
            }
            while (end + 1 < cols && act[end + 1] == EDGE)     // a lone flat cell is no gain
                end = cells_end(act, end + 1, cols);
            // written in steps of 16, which must not run into the next line
            int x0 = c * CELL, n = (end - c) * CELL;
            int over = x0 + align_up(n, 16) > out->stride ? CELL : 0;
            filter_cells(s, x0 - over, n + over, y0, y1);
            if (over && s->in->cells)   // that cell was flat, and not written in the input
                fill_cells(d + (c - 1) * CELL, out->stride, y1 - y0, CELL,
                           act[c - 1] == FULL ? 255 : 0);
        }
    }
}

// Two rows of twice the width for each row y0 to y1, from x0 on.
INLINE void double_run(const struct cells *s, struct ba_bitmap *big, int x0, int n, int y0, int y1)
{
    const struct ba_bitmap *in = s->out;
    uint16_t *mix = (uint16_t *) s->rows + 16;
    int from = x0 ? x0 - 1 : 0, to = x0 + n < in->w ? x0 + n + 1 : in->w;
    if (to <= from)
        to = from;
    for (int y = y0; y < y1; y++) {
        const uint8_t *near = in->px + (size_t) y * in->stride + from;
        for (int side = 0; side < 2; side++) {
            int other = side ? y + 1 : y - 1;
            const uint8_t *far = other < 0 || other >= in->h ? s->line :
                                 near + (side ? in->stride : -in->stride);
            uint16_t *d = mix + from;
            mix[x0 - 1] = 0;
#ifdef BA_NEON
            neon_mix_rows(d, near, far, align_up(to - from, 16));
#else
            for (int i = 0; i < to - from; i++)
                d[i] = 3 * near[i] + far[i];
#endif
            if (x0 + n + 1 > to)
                memset(mix + to, 0, 2 * (x0 + n + 1 - to));
            uint8_t *out = big->px + (size_t) (2 * y + side) * big->stride + 2 * x0;
#ifdef BA_NEON
            neon_double(out, mix + x0, n);
#else
            for (int i = x0; i < x0 + n; i++) {
                out[2 * (i - x0)] = (3 * mix[i] + mix[i - 1] + 8) >> 4;
                out[2 * (i - x0) + 1] = (3 * mix[i] + mix[i + 1] + 8) >> 4;
            }
#endif
        }
    }
}

// Twice the size, smoothly. Again only near the edges.
KERNEL("avx2", void, double_rows, (const struct cells *s, struct ba_bitmap *big), (s, big))
{
    const struct ba_bitmap *in = s->out;
    int cols = s->map_cols;
    memset(s->line, 0, align_up(in->w, 16) + 16);
    for (int r = 0; r * CELL < in->h; r++) {
        // A pixel next to a flat cell has at most one outer tap outside of what
        // made the cell flat, so the cell can stay flat.
        const uint8_t *act = s->map + (size_t) r * s->map_cols;
        uint8_t *flat = big->flat + (size_t) r * big->flat_cols;
        for (int c = 0; c < cols; c++)
            flat[c] = act[c] - 1;
        int y0 = r * CELL, y1 = y0 + CELL < in->h ? y0 + CELL : in->h;
        uint8_t *d = big->px + (size_t) 2 * y0 * big->stride;
        for (int c = 0, end; c < cols; c = end) {
            end = cells_end(act, c, cols);
            if (act[c] == EDGE)
                double_run(s, big, c * CELL, (end - c) * CELL, y0, y1);
            else
                fill_cells(d + 2 * c * CELL, big->stride, 2 * (y1 - y0), 2 * (end - c) * CELL,
                           act[c] == FULL ? 255 : 0);
        }
    }
}

INLINE void join_rows(uint8_t *restrict any, uint8_t *restrict all, const uint8_t *a,
                      const uint8_t *b, const uint8_t *c, int n)
{
#ifdef BA_NEON
    neon_join(any, all, a, b, c, n);
#else
    for (int i = 0; i < n; i++) {
        any[i] = a[i] | b[i] | c[i];
        all[i] = a[i] & b[i] & c[i];
    }
#endif
}

INLINE void groups16(uint8_t *cls, const uint8_t *any, const uint8_t *all)
{
#ifdef BA_NEON
    neon_groups(cls, any, all);
#else
    for (int c = 0; c < 16; c++, any += 4, all += 4) {
        uint32_t a, b, x, y;
        memcpy(&a, any - 1, 4);
        memcpy(&b, any + 1, 4);
        memcpy(&x, all - 1, 4);
        memcpy(&y, all + 1, 4);
        cls[c] = (~(x & y) ? BLANK : 0) | ((a | b) ? FULL : 0);
    }
#endif
}

INLINE void quad_run(uint8_t *restrict d, const uint8_t *near, const uint8_t *far, int part, int n)
{
#ifdef BA_NEON
    neon_quad(d, near, far, part, n);
#else
    for (int i = 0; i < n; i++) {
        int m[3];
        for (int k = 0; k < 3; k++)
            m[k] = part * near[i + k - 1] + (8 - part) * far[i + k - 1];
        d[4 * i] = (5 * m[1] + 3 * m[0] + 32) >> 6;
        d[4 * i + 1] = (7 * m[1] + m[0] + 32) >> 6;
        d[4 * i + 2] = (7 * m[1] + m[2] + 32) >> 6;
        d[4 * i + 3] = (5 * m[1] + 3 * m[2] + 32) >> 6;
    }
#endif
}

INLINE void twice_run(uint8_t *restrict d, const uint8_t *near, const uint8_t *far, int n)
{
#ifdef BA_NEON
    neon_twice(d, near, far, n);
#else
    for (int i = 0; i < n; i++) {
        int a = 3 * near[i - 1] + far[i - 1], b = 3 * near[i] + far[i], c = 3 * near[i + 1] + far[i + 1];
        d[2 * i] = (3 * b + a + 8) >> 4;
        d[2 * i + 1] = (3 * b + c + 8) >> 4;
    }
#endif
}

// A row near edges: n pixels from x0 on, made four times as wide and high.
INLINE void quad_line(uint8_t *restrict d, int stride, const uint8_t *up, const uint8_t *at,
                      const uint8_t *down, uint8_t *any, uint8_t *all, uint8_t *cls,
                      uint8_t *restrict map, int x0, int n)
{
    join_rows(any + x0 - 1, all + x0 - 1, up + x0 - 1, at + x0 - 1, down + x0 - 1, n + 2);
    int first = x0 / 4, groups = n / 4;
    for (int c = 0; c < groups; c += 16)
        groups16(cls + c, any + x0 + 4 * c, all + x0 + 4 * c);
    for (int c = 0; c < groups; c++)
        map[first + c] |= cls[c];
    for (int c = 0, end; c < groups; c = end) {
        for (end = c + 1; end < groups && cls[end] == cls[c];)
            end++;
        int x = x0 + 4 * c, len = 4 * (end - c);
        if (cls[c] != EDGE) {
            fill_cells(d + 4 * x, stride, 4, 4 * len, cls[c] == FULL ? 255 : 0);
            continue;
        }
        if (len % 8) {      // worked out in steps of 8
            x -= 4 * (x + len + 4) > stride ? 4 : 0;
            len += 4;
        }
        for (int k = 0; k < 4; k++)
            quad_run(d + (size_t) k * stride + 4 * x, at + x, (k < 2 ? up : down) + x,
                     k == 0 || k == 3 ? 5 : 7, len);
    }
}

// What six rows hold together: from a to b, of all pixels and of any.
INLINE void join_block(uint8_t *restrict any, uint8_t *restrict all, const struct ba_bitmap *in,
                       int y, int a, int b)
{
    int from = y > 0 ? y : 0, to = y + 6 < in->h ? y + 6 : in->h;
    bool whole = to - from == 6;
    const uint8_t *px = in->px + (size_t) from * in->stride;
    for (int i = a; i < b; i += 16) {
#ifdef BA_NEON
        neon_join_block(any + i, all + i, px + i, in->stride, to - from);
        if (!whole)
            vst1q_u8(all + i, vdupq_n_u8(0));
#else
        uint64_t v[2], o[2] = {0}, n[2] = {~UINT64_C(0), ~UINT64_C(0)};
        for (int k = 0; k < to - from; k++) {
            memcpy(v, px + (size_t) k * in->stride + i, 16);
            o[0] |= v[0], o[1] |= v[1];
            n[0] &= v[0], n[1] &= v[1];
        }
        if (!whole)
            n[0] = n[1] = 0;
        memcpy(any + i, o, 16);
        memcpy(all + i, n, 16);
#endif
    }
}

// The classes of a row of blocks near edges, of what is four times as large as `in` with a
// blank pixel around. n pixels from x0 on; y0 is the first of its four rows.
INLINE void map_blocks(uint8_t *restrict map, const struct ba_bitmap *in, uint8_t *any,
                       uint8_t *all, uint8_t *cls, int x0, int n, int y0)
{
    int a = x0 > 2 ? (x0 - 2) & ~15 : 0, b = x0 + n + 1 < in->w ? x0 + n + 1 : in->w;
    b = b > a ? b : a;
    join_block(any, all, in, y0 - 2, a, b);
    for (int i = 0; i < 2; i++) {
        uint8_t *v = i ? all : any;
        v[-1] = v[-2] = 0;
        memset(v + b, 0, x0 + n + 1 > b ? x0 + n + 1 - b : 0);
    }
    int groups = n / 4;
    for (int c = 0; c < groups; c += 16)
        groups16(cls + c, any + x0 - 1 + 4 * c, all + x0 - 1 + 4 * c);
    memcpy(map + x0 / 4, cls, groups);
}

enum { FLAT_GAP = 2 };      // shorter runs of flat blocks are always written

struct cell_run {
    int x, n;
};

// Two or four times the size with a blank pixel of `in` around, straight lines between
// the pixels. mem: 6 lines of `size` bytes, then 3 of `cells` for classes and the runs
// of a row of cells. Or only the map of it.
// want: only the cells with such blocks, in the layout of the map; the map is of no use then.
INLINE void grow_rows(int by, const struct ba_bitmap *in, struct ba_bitmap *big, uint8_t *mem,
                      int size, int cells, bool draw, const uint8_t *want)
{
    int w = in->w + 2, h = in->h + 2, cols = (w + CELL - 1) / CELL;
    memset(mem, 0, 3 * (size_t) size);
    uint8_t *up = mem + 16, *at = up + size, *down = at + size;
    uint8_t *any = down + size, *all = any + size, *cls = all + size;
    uint8_t *now = mem + 6 * (size_t) size + 1, *above = now + cells, *act = above + cells;
    memset(now - 1, BLANK, 3 * (size_t) cells);
    struct cell_run *run = (struct cell_run *) (mem + 6 * (size_t) size + align_up(3 * cells, 16));
    for (int y0 = 0; y0 < h; y0 += CELL) {
        uint8_t *swap = above;
        above = now;
        now = swap;
        classify_row(now, in, y0 / CELL, cols);
        for (int c = 0; c < cols; c++)
            act[c] = now[c] | now[c - 1] | above[c] | above[c - 1];
        int rows = h - y0 < CELL ? h - y0 : CELL, n = big->flat_cols;
        uint8_t *d = big->px + (size_t) by * y0 * big->stride;
        uint8_t *restrict map = big->flat + (size_t) (y0 * by / 16) * n;
        int per = 16 / by, wide = CELL * by / 16;     // pixels per block, blocks per cell
        int map_rows = (rows + per - 1) / per, runs = 0;
        for (int c = 0; c < cols && want; c++) {
            const uint8_t *row = want + (map - big->flat);
            int any_of = 0;
            for (int k = 0; k < map_rows; k++, row += n)
                for (int i = wide * c; i < wide * (c + 1) && i < n; i++)
                    any_of |= row[i];
            act[c] = any_of ? act[c] : 0;
        }
        memset(map, 0, (size_t) map_rows * n);
        for (int c = 0, end; c < cols; c = end) {
            end = cells_end(act, c, cols);
            if (act[c] == EDGE) {
                run[runs++] = (struct cell_run) {CELL * c, CELL * (end - c)};
                if (by == 4)        // worked out by the row
                    continue;
            }
            int to = wide * end < n ? wide * end : n;
            for (int k = 0; k < map_rows; k++)
                memset(map + k * n + wide * c, act[c], to - wide * c);
            if (!draw || !act[c] || act[c] == EDGE || (big->hollow && wide * (end - c) > FLAT_GAP))
                continue;
            fill_cells(d + by * CELL * c, big->stride, by * rows, by * CELL * (end - c),
                       act[c] == FULL ? 255 : 0);
        }
        for (int k = 0; k < map_rows && !draw && by == 4; k++) {
            for (int i = 0; i < runs; i++) {
                int x = run[i].x, len = run[i].n;
                map_blocks(map + k * n, in, any + 16, all + 16, cls, x,
                           ((x + len < w ? len : w - x) + 3) & ~3, y0 + 4 * k);
            }
        }
        for (int y = y0; y < y0 + rows && draw; y++, d += by * (size_t) big->stride) {
            swap = up;
            up = at;
            at = down;
            down = swap;
            if (y < in->h)
                memcpy(down + 1, in->px + (size_t) y * in->stride, in->w);
            else
                memset(down, 0, size - 16);
            for (int i = 0; i < runs; i++) {
                int x = run[i].x, len = run[i].n;
                if (by == 4) {
                    quad_line(d, big->stride, up, at, down, any, all, cls, map + (y - y0) / per * n,
                              x, ((x + len < w ? len : w - x) + 3) & ~3);
                    continue;
                }
                twice_run(d + 2 * x, at + x, up + x, len);
                twice_run(d + big->stride + 2 * x, at + x, down + x, len);
            }
        }
        for (int c = 0; c < map_rows * n; c++)
            map[c]--;
    }
}

KERNEL("avx2", void, quad_rows,
       (const struct ba_bitmap *in, struct ba_bitmap *big, uint8_t *mem, int size, int cells,
        const uint8_t *want),
       (in, big, mem, size, cells, want))
{
    grow_rows(4, in, big, mem, size, cells, true, want);
}

KERNEL("avx2", void, quad_map,
       (const struct ba_bitmap *in, struct ba_bitmap *big, uint8_t *mem, int size, int cells),
       (in, big, mem, size, cells))
{
    grow_rows(4, in, big, mem, size, cells, false, NULL);
}

KERNEL("avx2", void, twice_rows,
       (const struct ba_bitmap *in, struct ba_bitmap *big, uint8_t *mem, int size, int cells,
        const uint8_t *want),
       (in, big, mem, size, cells, want))
{
    grow_rows(2, in, big, mem, size, cells, true, want);
}

KERNEL("avx2", void, twice_map,
       (const struct ba_bitmap *in, struct ba_bitmap *big, uint8_t *mem, int size, int cells),
       (in, big, mem, size, cells))
{
    grow_rows(2, in, big, mem, size, cells, false, NULL);
}

static void *cell_room(struct ba_scratch *s, size_t need)
{
    if (need > s->n_cells) {
        ba_aligned_free(s->cells);
        s->cells = alloc_aligned(need);
        s->n_cells = s->cells ? need : 0;
    }
    return s->cells;
}

static int cells_of(int size)
{
    return (size + CELL - 1) / CELL;
}

// Each cell becomes four.
static void split_map(uint8_t *restrict to, int cols, int rows, const uint8_t *restrict from,
                      int from_cols)
{
    for (int y = 0; y < rows; y++) {
        const uint8_t *row = from + (size_t) (y / 2) * from_cols;
        for (int x = 0; x < cols; x++)
            to[(size_t) y * cols + x] = row[x / 2];
    }
}

// The last enlarging: 2 or 4 times. Or only the map for it, and the rest is left to those
// who read the pixels.
static bool grow_up(struct ba_scratch *s, struct ba_bitmap *b, int by, bool small)
{
    if (b->w >= INT32_MAX >> 3 || b->h >= INT32_MAX >> 3)
        return false;
    struct ba_bitmap big = {
        .x = by * (b->x - 1), .y = by * (b->y - 1), .w = by * (b->w + 2), .h = by * (b->h + 2),
    };
    if (small) {
        big.flat_cols = (big.w + 15) / 16;
        big.flat = ba_spare_get((size_t) big.flat_cols * ((big.h + 15) / 16), &big.flat_room);
        big.by = by;
        big.serial = next_serial();
        if (!big.flat)
            return false;
    } else if (!alloc_bitmap(&big, big.x, big.y, big.w, big.h, true)) {
        return false;
    }
    big.hollow = !small && s->hollow;
    int size = align_up(b->w + 2, 64) + 64;
    int cells = align_up(cells_of(b->w + 2), 8) + 9;
    if (!cell_room(s, 6 * (size_t) size + align_up(3 * cells, 16) +
                      cells * sizeof(struct cell_run))) {
        ba_bitmap_free(&big);
        return false;
    }
    if (small) {
        (by == 4 ? quad_map : twice_map)(b, &big, s->cells, size, cells);
        big.px = b->px;
        big.room = b->room;
        big.stride = b->stride;
        *b = big;
        return true;
    }
    (by == 4 ? quad_rows : twice_rows)(b, &big, s->cells, size, cells, NULL);
    ba_bitmap_free(b);
    *b = big;
    return true;
}

static bool enlarge(struct ba_bitmap *b)
{
    struct ba_scratch s = {0};
    int by = b->by, per = 16 / by, w = b->w / by - 2, h = b->h / by - 2;
    // resolve_lean() left some out
    for (int y = 0; y < h; y++) {
        const uint8_t *row = b->flat + (size_t) ((y + 1) / per) * b->flat_cols;
        for (int c = 0; c < b->flat_cols; c++) {
            int x0 = c * per - 1, x1 = x0 + per;
            x0 = x0 > 0 ? x0 : 0;
            x1 = x1 < w ? x1 : w;
            if (row[c] < 2 && x0 < x1)
                memset(b->px + (size_t) y * b->stride + x0, row[c] ? 255 : 0, x1 - x0);
        }
    }
    struct ba_bitmap in = {
        .px = b->px, .x = b->x / by + 1, .y = b->y / by + 1, .w = b->w / by - 2, .h = b->h / by - 2,
        .stride = b->stride, .room = b->room,
    };
    if (!grow_up(&s, &in, by, false))
        return false;
    ba_spare_put(b->flat, b->flat_room);
    *b = in;
    ba_aligned_free(s.cells);
    return true;
}

static uint8_t block_class(const uint8_t *p, int stride, int w, int h)
{
#ifdef BA_NEON
    if (w == 16 && h == 16)
        return neon_block_class(p, stride);
#endif
    uint64_t any = 0, all = ~UINT64_C(0), v;
    for (int y = 0; y < h; y++, p += stride) {
        int x = 0;
        for (; x + 8 <= w; x += 8) {
            memcpy(&v, p + x, 8);
            any |= v;
            all &= v;
        }
        for (; x < w; x++) {
            any |= p[x];
            all &= p[x] | ~UINT64_C(0xff);
        }
        if (any && ~all)
            return 2;
    }
    return any != 0;
}

void ba_bitmap_classify(struct ba_bitmap *b)
{
    for (int y = 0; y < b->h && b->flat; y += 16) {
        uint8_t *map = b->flat + (size_t) (y / 16) * b->flat_cols;
        const uint8_t *px = b->px + (size_t) y * b->stride;
        for (int x = 0; x < b->w; x += 16)
            map[x / 16] = block_class(px + x, b->stride, b->w - x < 16 ? b->w - x : 16,
                                      b->h - y < 16 ? b->h - y : 16);
    }
}

// 0 if the clip hides all of these pixels, 1 if none, 2 otherwise.
static int clip_class(const struct ba_bitmap *clip, int x0, int y0, int x1, int y1, bool inverse)
{
    int a = x0 > 0 ? x0 : 0, b = y0 > 0 ? y0 : 0;
    int c = x1 < clip->w ? x1 : clip->w, d = y1 < clip->h ? y1 : clip->h;
    if (!clip->px || a >= c || b >= d)
        return inverse;
    if (!clip->flat)
        return 2;
    bool cut = x0 < 0 || y0 < 0 || x1 > clip->w || y1 > clip->h;
    int cls = cut ? 0 : clip->flat[(size_t) (b / 16) * clip->flat_cols + a / 16];
    for (int y = b / 16; y <= (d - 1) / 16; y++) {
        for (int x = a / 16; x <= (c - 1) / 16; x++) {
            if (clip->flat[(size_t) y * clip->flat_cols + x] != cls)
                return 2;
        }
    }
    return cls < 2 && inverse ? !cls : cls;
}

// d may be a.
KERNEL("avx2", void, mul_to,
       (uint8_t *d, const uint8_t *a, const uint8_t *b, int n, uint8_t flip), (d, a, b, n, flip))
{
    int i = 0;
#ifdef BA_NEON
    i = neon_mul(d, a, b, n, flip);
#endif
    for (; i < n; i++)
        d[i] = (uint16_t) (a[i] * (uint8_t) (b[i] ^ flip) + 255) >> 8;
}

// Writes the flat ones that were left out around the blocks of `want`: they are read there.
static void fill_near(const struct ba_bitmap *a, const uint8_t *want)
{
    int per = 16 / a->by, w = a->w / a->by - 2, h = a->h / a->by - 2;
    int cols = a->flat_cols, rows = (a->h + 15) / 16;
    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < cols; c++) {
            uint8_t cls = a->flat[(size_t) r * cols + c];
            bool near = false;
            for (int k = r - 1; k <= r + 1 && cls < 2; k++)
                for (int i = c - 1; i <= c + 1; i++)
                    near |= k >= 0 && k < rows && i >= 0 && i < cols && want[(size_t) k * cols + i];
            if (!near)
                continue;
            int x0 = c * per - 1, x1 = x0 + per < w ? x0 + per : w, y0 = r * per - 1;
            int y1 = y0 + per < h ? y0 + per : h;
            x0 = x0 > 0 ? x0 : 0;
            for (int y = y0 > 0 ? y0 : 0; y < y1 && x0 < x1; y++)
                memset(a->px + (size_t) y * a->stride + x0, cls ? 255 : 0, x1 - x0);
        }
    }
}

bool ba_bitmap_split(struct ba_scratch *s, struct ba_bitmap *soft, struct ba_bitmap *cut,
                         const struct ba_bitmap *a, const struct ba_bitmap *clip, int dx, int dy,
                         bool inverse)
{
    int by = a->by, per = by ? 16 / by : 0, cols = a->flat_cols, rows = (a->h + 15) / 16;
    int cx = a->x - dx - clip->x, cy = a->y - dy - clip->y, n_soft = 0, n_cut = 0;
    size_t blocks = (size_t) cols * rows, map_room;
    *soft = *cut = (struct ba_bitmap) {.x = a->x, .y = a->y};
    uint8_t *map = ba_spare_get(blocks, &map_room);
    if (!map)
        return false;
    // 3: in the other one. Never between two blocks that are drawn as one run.
    for (int r = 0; r < rows; r++) {
        int y1 = 16 * r + 16 < a->h ? 16 * r + 16 : a->h;
        for (int c = 0; c < cols; c++) {
            size_t i = (size_t) r * cols + c;
            map[i] = a->flat ? a->flat[i] : 2;
            if (!map[i])
                continue;
            int x1 = 16 * c + 16 < a->w ? 16 * c + 16 : a->w;
            int cls = clip_class(clip, cx + 16 * c, cy + 16 * r, cx + x1, cy + y1, inverse);
            if (cls && !a->flat)
                map[i] = block_class(a->px + (size_t) 16 * r * a->stride + 16 * c, a->stride,
                                     x1 - 16 * c, y1 - 16 * r);
            if (!map[i])
                continue;
            map[i] = cls == 1 ? map[i] : cls ? 4 : 3;
            n_soft += cls == 1;
            n_cut += cls == 2;
        }
    }
    bool ok = true;
    if (n_cut && !by) {
        ok = alloc_bitmap(cut, a->x, a->y, a->w, a->h, true);
        for (int r = 0; r < rows && ok; r++) {
            for (int c = 0; c < cols; c++) {
                size_t i = (size_t) r * cols + c;
                cut->flat[i] = map[i] == 4 ? 2 : 3;
                if (map[i] != 4)
                    continue;
                map[i] = 3;
                int n = 16 * c + 16 < a->w ? 16 : a->w - 16 * c;
                // read below, and may not be written
                for (int y = 16 * r; y < 16 * r + 16 && y < a->h && a->hollow && a->flat[i] == 1; y++)
                    memset(a->px + (size_t) y * a->stride + 16 * c, 255, n);
            }
        }
    } else if (n_cut) {
        int w = a->w / by - 2, h = a->h / by - 2;
        int size = align_up(w + 2, 64) + 64, cells = align_up(cells_of(w + 2), 8) + 9;
        ok = alloc_bitmap(cut, a->x, a->y, a->w, a->h, true) &&
             cell_room(s, 6 * (size_t) size + align_up(3 * cells, 16) +
                          cells * sizeof(struct cell_run) + blocks);
        if (ok) {
            uint8_t *want = s->cells + 6 * (size_t) size + align_up(3 * cells, 16) +
                            cells * sizeof(struct cell_run);
            for (size_t i = 0; i < blocks; i++)
                want[i] = map[i] == 4;
            fill_near(a, want);
            struct ba_bitmap in = {.px = a->px, .w = w, .h = h, .stride = a->stride};
            (by == 4 ? quad_rows : twice_rows)(&in, cut, s->cells, size, cells, want);
            for (size_t i = 0; i < blocks; i++) {
                cut->flat[i] = want[i] ? 2 : 3;
                map[i] = want[i] ? 3 : map[i];
            }
        }
    }
    for (int r = 0; r < rows && ok && n_cut; r++) {
        for (int c = 0, end; c < cols; c = end) {
            const uint8_t *row = cut->flat + (size_t) r * cols;
            for (end = c + 1; end < cols && row[end] == row[c];)
                end++;
            if (row[c] != 2)
                continue;
            int x0 = 16 * c, x1 = 16 * end < a->w ? 16 * end : a->w;
            for (int y = 16 * r; y < 16 * r + 16 && y < a->h; y++) {
                uint8_t *d = cut->px + (size_t) y * cut->stride;
                const uint8_t *from_a = by ? d : a->px + (size_t) y * a->stride;
                int k = y + cy, from = x0, to = x1;
                if (!clip->px || k < 0 || k >= clip->h) {
                    from = to = x1;
                } else {
                    from = from > -cx ? from : -cx;
                    from = from < x1 ? from : x1;
                    to = to < clip->w - cx ? to : clip->w - cx;
                    to = to > from ? to : from;
                }
                if (!inverse) {
                    memset(d + x0, 0, from - x0);
                    memset(d + to, 0, x1 - to);
                } else if (!by) {
                    memcpy(d + x0, from_a + x0, from - x0);
                    memcpy(d + to, from_a + to, x1 - to);
                }
                const uint8_t *flat = clip->flat ? clip->flat + (size_t) (k / 16) * clip->flat_cols
                                                 : NULL;
                for (int x = from, e; x < to; x = e) {
                    int cls = flat ? flat[(x + cx) / 16] : 2;
                    e = (x + cx) / 16 + 1;
                    while (flat && 16 * e - cx < to && flat[e] == cls)
                        e++;
                    e = flat && 16 * e - cx < to ? 16 * e - cx : to;
                    if (cls == 2)
                        mul_to(d + x, from_a + x, clip->px + (size_t) k * clip->stride + x + cx,
                               e - x, inverse ? 255 : 0);
                    else if (cls == inverse)
                        memset(d + x, 0, e - x);
                    else if (!by)
                        memcpy(d + x, from_a + x, e - x);
                }
            }
        }
    }
    if (ok && n_soft) {
        *soft = *a;
        soft->flat = map;
        soft->flat_room = map_room;
        soft->serial = next_serial();
        soft->cells = NULL;
        int h = by ? a->h / by - 2 : 0;
        if (by)
            soft->px = ba_spare_get((size_t) a->stride * h, &soft->room);
        for (int r = 0, y = 0; r < rows && soft->px && by; r++) {
            if (!memchr(map + (size_t) r * cols, 2, cols))
                continue;
            // with the pixels around, see ass_nv_image_small_copy()
            int from = r * per - 2, to = r * per + per < h ? r * per + per : h;
            y = y > from ? y : from;
            if (y < to)
                memcpy(soft->px + (size_t) y * a->stride, a->px + (size_t) y * a->stride,
                       (size_t) a->stride * (to - y));
            y = to;
        }
        ok = soft->px;
        map = NULL;
    }
    ba_spare_put(map, map ? map_room : 0);
    if (!ok)
        ba_split_free(soft, cut);
    return ok;
}

void ba_split_free(struct ba_bitmap *soft, struct ba_bitmap *cut)
{
    if (!soft->by) {
        ba_spare_put(soft->flat, soft->flat_room);
        *soft = (struct ba_bitmap) {0};
    }
    ba_bitmap_free(soft);
    ba_bitmap_free(cut);
}

#define SMALL_SIDE 96
#define SMALL_LINE (SMALL_SIDE + 48)

INLINE void copy16(uint8_t *restrict d, const uint8_t *restrict s)
{
#ifdef BA_NEON
    vst1q_u8(d, vld1q_u8(s));
#else
    memcpy(d, s, 16);
#endif
}

// Of a small bitmap all is filtered: sorting its cells takes longer than it saves.
KERNEL("avx2", void, blur_small,
       (struct ba_bitmap *restrict out, const struct ba_bitmap *restrict in,
        const struct taps *kx, const struct taps *ky, uint8_t *mem),
       (out, in, kx, ky, mem))
{
    int rx = kx->r, ry = ky->r, w = align_up(in->w, 16), n = align_up(out->w, 16);
    // `in` with blank rows around it, and room for one line with blank ends
    uint8_t *line = mem + (size_t) SMALL_LINE * (in->h + 4 * CELL_TAPS);
    uint8_t *row = mem + (size_t) SMALL_LINE * 2 * ry;
    memset(line, 0, 2 * SMALL_LINE);
    memset(mem, 0, (size_t) SMALL_LINE * 2 * ry);
    for (int y = 0; y < in->h; y++, row += SMALL_LINE) {
        for (int x = 0; x < w; x += 16)
            copy16(row + x, in->px + (size_t) y * in->stride + x);
        memset(row + in->w, 0, 16);
    }
    memset(row, 0, (size_t) SMALL_LINE * 2 * ry);
    for (int y = 0; y < out->h; y++) {
        weigh_line(line + 16, mem + (size_t) y * SMALL_LINE, SMALL_LINE, ky, w);
        weigh_line(out->px + (size_t) y * out->stride, line + 16 - 2 * rx, 1, kx, n);
    }
}

static bool blur_cells(struct ba_scratch *s, struct ba_bitmap *b, double var_x, double var_y,
                       int level, bool *done)
{
    struct cells job = {.in = b};
    struct ba_bitmap out, big;
    *done = false;
    if (!make_taps(&job.kx, var_x) || !make_taps(&job.ky, var_y))
        return true;
    int rx = job.kx.r, ry = job.ky.r;
    if (b->w >= INT32_MAX >> (level + 1) || b->h >= INT32_MAX >> (level + 1) ||
        !alloc_bitmap(&out, b->x - rx, b->y - ry, b->w + 2 * rx, b->h + 2 * ry, true))
        return false;
    if (!level && !b->cells && out.w <= SMALL_SIDE && out.h <= SMALL_SIDE) {
        if (!cell_room(s, (SMALL_SIDE + 48) * (SMALL_SIDE + 4 * CELL_TAPS + 2))) {
            ba_bitmap_free(&out);
            return false;
        }
        blur_small(&out, b, &job.kx, &job.ky, s->cells);
        memset(out.flat, 2, (size_t) out.flat_cols * ((out.h + 15) / 16));
        ba_bitmap_free(b);
        *b = out;
        *done = true;
        return true;
    }
    int size = align_up(cells_of(out.w), 8) + 9;
    size_t classes = align_up(3 * size, 16), line = align_up(out.w + 96, 16);
    size_t work = classes + (1 + CELL + 2 * CELL_TAPS) * line, maps = 0;
    size_t wide = align_up((out.w << level >> 1) + 96, 16);
    for (int i = 0; i < level; i++)
        maps += (size_t) cells_of(out.w << i) * cells_of(out.h << i);
    work = work > 3 * wide ? work : 3 * wide;
    if (!cell_room(s, work + maps)) {
        ba_bitmap_free(&out);
        return false;
    }
    job.out = &out;
    job.line = s->cells + classes;
    job.rows = job.line + line;
    job.row_size = line;
    job.map = level ? s->cells + work : NULL;
    job.map_cols = cells_of(out.w);
    blur_rows(&job, s->cells, size);
    job.line = s->cells;
    job.rows = s->cells + wide;
    for (int i = 0; i < level; i++) {
        if (!alloc_bitmap(&big, out.x * 2, out.y * 2, out.w * 2, out.h * 2, true)) {
            ba_bitmap_free(&out);
            return false;
        }
        double_rows(&job, &big);
        ba_bitmap_free(&out);
        out = big;
        if (i + 1 < level) {
            int cols = cells_of(out.w), rows = cells_of(out.h);
            uint8_t *next = job.map + (size_t) job.map_cols * cells_of(out.h / 2);
            split_map(next, cols, rows, job.map, job.map_cols);
            job.map = next;
            job.map_cols = cols;
        }
    }
    ba_bitmap_free(b);
    *b = out;
    *done = true;
    return true;
}

// Whether ba_bitmap_blur() reads only what is near edges.
static bool by_cells(const struct ba_soft *soft, bool small)
{
    struct taps k;
    bool plain = soft->var_x < 1e-3 && soft->var_y < 1e-3;
    if (!soft->on || soft->level_x != soft->level_y || soft->passes)
        return false;
    // quad_line() also reads a bit of what is flat
    if (plain && soft->quad && !small)
        return false;
    return plain ? soft->quad || soft->level_x : make_taps(&k, soft->var_x) && make_taps(&k, soft->var_y);
}

bool ba_bitmap_blur(struct ba_scratch *s, struct ba_bitmap *b, const struct ba_soft *soft)
{
    if (!b->px || !soft->on)
        return true;
    int lx = soft->level_x, ly = soft->level_y, passes = soft->passes;
    double var_x = soft->var_x, var_y = soft->var_y;
    if (lx == ly && !passes) {
        // the last step can do without a blur before it
        bool plain = var_x < 1e-3 && var_y < 1e-3;
        int last = soft->quad ? 2 : plain && lx == 1;
        bool done = lx == last && plain;
        if (!done && !blur_cells(s, b, var_x, var_y, lx - last, &done))
            return false;
        if (done)
            return !last || grow_up(s, b, 1 << last, s->small);
    }
    int pad_x = ceil(3 * sqrt(var_x)) + (lx ? 1 : passes);
    int pad_y = ceil(3 * sqrt(var_y)) + (ly ? 1 : passes);
    struct blur blur = {s, &s->planes[0], &s->planes[1]};
    struct image in = {b, pad_x, pad_y, b->w + 2 * pad_x, b->h + 2 * pad_y};
    struct ba_bitmap out;
    if (in.w > INT32_MAX >> lx || in.h > INT32_MAX >> ly ||
        !ba_bitmap_alloc(&out, (b->x - pad_x) * (1 << lx), (b->y - pad_y) * (1 << ly),
                         in.w << lx, in.h << ly))
        return false;
    bool direct = !lx && !ly && !passes, joint = lx && ly && !passes;
    bool ok = convolve(&blur, &in, var_x, var_y, direct ? &out : NULL);
    for (int i = joint; i < lx; i++)
        ok = ok && grow_across(&blur);
    for (int i = joint; i < ly; i++)
        ok = ok && grow_down(&blur);
    for (int i = 0; i < passes; i++)
        ok = ok && soften(&blur);
    if (joint)
        ok = ok && grow_out(&blur, &out);
    else if (ok && !direct)
        store(&out, blur.p);
    if (!ok) {
        ba_bitmap_free(&out);
        return false;
    }
    ba_bitmap_free(b);
    *b = out;
    return true;
}

void ba_scratch_free(struct ba_scratch *s)
{
    ba_path_free(&s->path);
    ba_aligned_free(s->acc);
    free(s->hit);
    ba_aligned_free(s->planes[0].px);
    ba_aligned_free(s->planes[1].px);
    free(s->blank);
    ba_aligned_free(s->ring);
    ba_aligned_free(s->cells);
    ba_aligned_free(s->lean_mem);
    free(s->pts);
    free(s->bounds);
}
