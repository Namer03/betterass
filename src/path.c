#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "crumb.h"
#include "cpu.h"
#include "raster.h"
#include "spare.h"

#define DETAIL 0.12

void ba_path_free(struct ba_path *p)
{
    ba_crumb_free(p->x);
    ba_crumb_free(p->y);
    ba_crumb_free(p->end);
    *p = (struct ba_path) {0};
}

bool ba_path_room(struct ba_path *p, int points, int ends)
{
    if (points > p->cap) {
        int cap = p->cap * 2 > points ? p->cap * 2 : points;
        float *x = ba_crumb_resize(p->x, cap * sizeof(*x));
        p->x = x ? x : p->x;
        float *y = ba_crumb_resize(p->y, cap * sizeof(*y));
        p->y = y ? y : p->y;
        if (!x || !y)
            return false;
        p->cap = cap;
    }
    if (ends > p->cap_ends) {
        int cap = p->cap_ends * 2 > ends ? p->cap_ends * 2 : ends;
        int *end = ba_crumb_resize(p->end, cap * sizeof(*end));
        if (!end)
            return false;
        p->end = end;
        p->cap_ends = cap;
    }
    return true;
}

KERNEL("avx2,fma", int, farthest,
       (const float *restrict x, const float *restrict y, int a, int b, float *worst),
       (x, y, a, b, worst))
{
    float dx = x[b] - x[a], dy = y[b] - y[a], len = dx * dx + dy * dy;
    float ux = len > 0 ? dx / len : 0, uy = len > 0 ? dy / len : 0;
    floats far = {0}, zero = {0}, one = zero + 1, px, py;
    ints at = {0}, step;
    for (int k = 0; k < LANES; k++)
        step[k] = a + 1 + k;
    at -= 1;
    int i = a + 1;
    for (; i + LANES <= b; i += LANES, step += LANES) {
        memcpy(&px, x + i, sizeof(px));
        memcpy(&py, y + i, sizeof(py));
        px -= x[a];
        py -= y[a];
        floats t = px * ux + py * uy;
        t = PICK(t < zero, zero, t);
        t = PICK(t > one, one, t);
        px -= t * dx;
        py -= t * dy;
        floats d = px * px + py * py;
        ints more = d > far;
        at = (step & more) | (at & ~more);
        far = PICK(more, d, far);
    }
    int best = at[0];
    *worst = far[0];
    for (int k = 1; k < LANES; k++) {
        if (far[k] > *worst) {
            *worst = far[k];
            best = at[k];
        }
    }
    for (; i < b; i++) {
        float px = x[i] - x[a], py = y[i] - y[a];
        float t = px * ux + py * uy;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        px -= t * dx;
        py -= t * dy;
        float d = px * px + py * py;
        if (d > *worst) {
            *worst = d;
            best = i;
        }
    }
    return best;
}

struct range {
    int a, b;
};

static void thin(const float *x, const float *y, int n, float tol, uint8_t *keep,
                 struct range *stack)
{
    int far = 0, depth = 0;
    float reach = 0, worst;
    for (int i = 1; i < n; i++) {
        float dx = x[i] - x[0], dy = y[i] - y[0];
        if (dx * dx + dy * dy > reach) {
            reach = dx * dx + dy * dy;
            far = i;
        }
    }
    keep[0] = keep[far] = keep[n] = 1;
    stack[depth++] = (struct range) {0, far};
    stack[depth++] = (struct range) {far, n};
    while (depth) {
        struct range s = stack[--depth];
        if (s.b - s.a < 2)
            continue;
        int mid = farthest(x, y, s.a, s.b, &worst);
        if (mid < 0 || worst <= tol * tol)
            continue;
        keep[mid] = 1;
        stack[depth++] = (struct range) {s.a, mid};
        stack[depth++] = (struct range) {mid, s.b};
    }
}

static bool add_contour(struct ba_path *out, const float *x, const float *y, int n, float tol,
                        uint8_t *keep, struct range *stack)
{
    memset(keep, !stack, n + 1);
    if (stack)
        thin(x, y, n, tol, keep, stack);
    int kept = 0;
    for (int i = 0; i < n; i++)
        kept += keep[i];
    if (kept < 3)
        memset(keep, 1, n);
    if (!ba_path_room(out, out->n + (kept < 3 ? n : kept), out->n_ends + 1))
        return false;
    for (int i = 0; i < n; i++) {
        if (!keep[i])
            continue;
        out->x[out->n] = x[i];
        out->y[out->n++] = y[i];
    }
    out->end[out->n_ends++] = out->n;
    return true;
}

// The outline as it is. It must be made of lines only.
bool ba_path_lines(struct ba_path *out, const struct ba_outline *o)
{
    if (!o->n_pts)
        return true;
    if (!ba_path_room(out, o->n_pts, 1))
        return false;
    for (int i = 0; i < o->n_pts; i++) {
        out->x[i] = o->pts[i].x;
        out->y[i] = o->pts[i].y;
    }
    out->n = o->n_pts;
    for (int i = 0; i < o->n_segs; i++) {
        if (!(o->segs[i] & SEG_END))
            continue;
        if (!ba_path_room(out, out->n, out->n_ends + 1))
            return false;
        out->end[out->n_ends++] = i + 1;
    }
    return true;
}

// `quick`: curves become as few lines as may be, but no point is left out for being on a
// line between others. Finding those takes longer than it saves in a shape drawn once.
bool ba_path_simplify(struct ba_path *out, const struct ba_outline *o, double scale, bool quick)
{
    double m[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    double tol = DETAIL / scale;
    struct ba_lines l = {0};
    bool ok = ba_flatten(&l, o, m, quick ? tol : tol / 2);
    // all lists for the moment in one piece
    int n = l.n + 4;
    size_t room;
    float *x = (float *) ba_spare_get(n * (4 * sizeof(*x) + sizeof(struct range) + 1), &room);
    float *y = x + n;
    struct ba_path all = {.x = y + n, .y = y + 2 * n, .cap = n};
    struct range *stack = (struct range *) (y + 3 * n);
    uint8_t *keep = (uint8_t *) (stack + n);
    const struct ba_line *v = l.v;
    ok = ok && x;
    for (int i = 0, from = 0; ok && i < l.n; i++) {
        x[i - from] = v[i].x0;
        y[i - from] = v[i].y0;
        if (i + 1 < l.n && v[i].x1 == v[i + 1].x0 && v[i].y1 == v[i + 1].y0 &&
            (v[i].x1 != v[from].x0 || v[i].y1 != v[from].y0))
            continue;
        int n = i + 1 - from;
        x[n] = v[i].x1;
        y[n] = v[i].y1;
        ok = add_contour(&all, x, y, n, tol, keep, quick ? NULL : stack);
        from = i + 1;
    }
    ok = ok && ba_path_room(out, out->n + all.n, out->n_ends + all.n_ends);
    if (ok && all.n) {
        memcpy(out->x + out->n, all.x, all.n * sizeof(*x));
        memcpy(out->y + out->n, all.y, all.n * sizeof(*x));
        for (int i = 0; i < all.n_ends; i++)
            out->end[out->n_ends++] = out->n + all.end[i];
        out->n += all.n;
    }
    ba_crumb_free(all.end);
    ba_lines_free(&l);
    if (x)
        ba_spare_put((uint8_t *) x, room);
    return ok;
}

static bool add_point(void *ctx, struct ba_dvec p)
{
    struct ba_path *out = ctx;
    if (!ba_path_room(out, out->n + 1, out->n_ends + 1))
        return false;
    out->x[out->n] = p.x;
    out->y[out->n++] = p.y;
    return true;
}

bool ba_path_near(struct ba_path *out, const struct ba_outline *o, double m[3][3], double tol,
                  const struct ba_rect *crop)
{
    // a pixel more on each side, for rounding
    double x0 = crop->x0 - 1, x1 = crop->x1 + 1, y0 = crop->y0 - 1, y1 = crop->y1 + 1;
    double sx = m[0][0] / m[2][2], dx = m[0][2] / m[2][2];
    double sy = m[1][1] / m[2][2], dy = m[1][2] / m[2][2];
    struct ba_dvec p[4], start = {0};
    int side[4], start_side = 0;
    int first = 0, at = 0, from = out->n;
    int aside = 0;      // the sides that all since the last point added is on
    for (int i = 0; i < o->n_segs; i++) {
        int kind = o->segs[i] & SEG_COUNT;
        bool end = o->segs[i] & SEG_END;
        for (int k = at == first ? 0 : 1; k <= kind; k++) {
            if (end && k == kind) {
                p[k] = start;
                side[k] = start_side;
                continue;
            }
            const struct ba_vec *v = &o->pts[at + k];
            p[k] = (struct ba_dvec) {v->x * sx + dx, v->y * sy + dy};
            side[k] = (p[k].x < x0) | (p[k].x > x1) << 1 | (p[k].y < y0) << 2 | (p[k].y > y1) << 3;
            if (k)
                continue;
            start = p[0];
            start_side = side[0];
            if (!add_point(out, start))
                return false;
        }
        int all = side[0];
        for (int k = 1; k <= kind; k++)
            all &= side[k];
        if (aside & all) {
            aside &= all;
        } else {
            if ((aside && !add_point(out, p[0])) ||
                (!all && !ba_walk(p, kind, tol, add_point, out)))
                return false;
            aside = all;
        }
        p[0] = p[kind];
        side[0] = side[kind];
        at += kind;
        if (!end)
            continue;
        // it closes by itself, and two points hold nothing
        if (!aside && out->n > from + 1)
            out->n--;
        if (out->n < from + 3)
            out->n = from;
        else
            out->end[out->n_ends++] = out->n;
        from = out->n;
        first = at;
        aside = 0;
    }
    out->n = from;
    return true;
}

KERNEL("avx2,fma", void, affine,
       (float *restrict ox, float *restrict oy, const float *restrict x, const float *restrict y, const float *m, int n),
       (ox, oy, x, y, m, n))
{
    float a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5];
    for (int i = 0; i < n; i++) {
        ox[i] = a * x[i] + b * y[i] + c;
        oy[i] = d * x[i] + e * y[i] + f;
    }
}

bool ba_path_add(struct ba_path *out, const struct ba_path *p, double m[3][3])
{
    if (!ba_path_room(out, out->n + p->n, out->n_ends + p->n_ends))
        return false;
    float *ox = out->x + out->n, *oy = out->y + out->n;
    if (m[2][0] == 0 && m[2][1] == 0) {
        float k[6];
        for (int i = 0; i < 6; i++)
            k[i] = m[i / 3][i % 3] / m[2][2];
        affine(ox, oy, p->x, p->y, k, p->n);
    } else {
        for (int i = 0; i < p->n; i++) {
            double x = p->x[i], y = p->y[i];
            double z = m[2][0] * x + m[2][1] * y + m[2][2];
            double w = 1 / (z > 0.0625 ? z : 0.0625);
            ox[i] = (m[0][0] * x + m[0][1] * y + m[0][2]) * w;
            oy[i] = (m[1][0] * x + m[1][1] * y + m[1][2]) * w;
        }
    }
    for (int i = 0; i < p->n_ends; i++)
        out->end[out->n_ends + i] = out->n + p->end[i];
    out->n += p->n;
    out->n_ends += p->n_ends;
    return true;
}
