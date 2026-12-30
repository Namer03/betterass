#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "crumb.h"
#include "num.h"
#include "outline.h"
#include "spare.h"

static bool in_range(int64_t v)
{
    return v >= -BA_COORD_MAX && v <= BA_COORD_MAX;
}

static bool grow(void *arr, int *cap, int need, size_t size)
{
    if (need <= *cap)
        return true;
    int want = *cap * 2 > need ? *cap * 2 : need + 16;
    void **slot = arr;
    void *grown = ba_crumb_resize(*slot, want * size);
    if (!grown)
        return false;
    *slot = grown;
    *cap = want;
    return true;
}

bool ba_outline_point(struct ba_outline *o, struct ba_vec p)
{
    if (!in_range(p.x) || !in_range(p.y) ||
        !grow(&o->pts, &o->cap_pts, o->n_pts + 1, sizeof(*o->pts)))
        return false;
    o->pts[o->n_pts++] = p;
    return true;
}

bool ba_outline_seg(struct ba_outline *o, uint8_t seg)
{
    if (!grow(&o->segs, &o->cap_segs, o->n_segs + 1, 1))
        return false;
    o->segs[o->n_segs++] = seg;
    return true;
}

bool ba_outline_rect(struct ba_outline *o, int x0, int y0, int x1, int y1)
{
    return ba_outline_point(o, (struct ba_vec) {x0, y0}) &&
           ba_outline_point(o, (struct ba_vec) {x1, y0}) &&
           ba_outline_point(o, (struct ba_vec) {x1, y1}) &&
           ba_outline_point(o, (struct ba_vec) {x0, y1}) &&
           ba_outline_seg(o, SEG_LINE) && ba_outline_seg(o, SEG_LINE) &&
           ba_outline_seg(o, SEG_LINE) && ba_outline_seg(o, SEG_LINE | SEG_END);
}

void ba_outline_free(struct ba_outline *o)
{
    ba_crumb_free(o->pts);
    ba_crumb_free(o->segs);
    *o = (struct ba_outline) {0};
}

struct ba_rect ba_outline_cbox(const struct ba_outline *o)
{
    if (!o->n_pts)
        return (struct ba_rect) {0};
    struct ba_rect r = {o->pts[0].x, o->pts[0].y, o->pts[0].x, o->pts[0].y};
    for (int i = 1; i < o->n_pts; i++) {
        struct ba_vec p = o->pts[i];
        r.x0 = p.x < r.x0 ? p.x : r.x0;
        r.y0 = p.y < r.y0 ? p.y : r.y0;
        r.x1 = p.x > r.x1 ? p.x : r.x1;
        r.y1 = p.y > r.y1 ? p.y : r.y1;
    }
    return r;
}

bool ba_outline_rotate90(struct ba_outline *o, int32_t dx, int32_t dy)
{
    for (int i = 0; i < o->n_pts; i++) {
        int64_t x = (int64_t) dx + o->pts[i].y;
        int64_t y = (int64_t) dy - o->pts[i].x;
        if (!in_range(x) || !in_range(y))
            return false;
        o->pts[i] = (struct ba_vec) {x, y};
    }
    return true;
}

static bool contour_from_ft(struct ba_outline *o, const FT_Vector *p,
                            const uint8_t *tags, int n)
{
    int first = FT_CURVE_TAG(tags[0]);
    int last = FT_CURVE_TAG(tags[n - 1]);
    if (first == FT_CURVE_TAG_CUBIC)
        return false;
    for (int i = 0; i < n; i++) {
        if (!in_range(p[i].x) || !in_range(p[i].y))
            return false;
    }

    int count = n;
    if (first == FT_CURVE_TAG_CONIC) {
        struct ba_vec start = {p[n - 1].x, -p[n - 1].y};
        if (last == FT_CURVE_TAG_CUBIC)
            return false;
        if (last == FT_CURVE_TAG_CONIC) {
            start.x = (start.x + p[0].x) >> 1;
            start.y = (start.y - p[0].y) >> 1;
        } else {
            count--;
        }
        if (!ba_outline_point(o, start))
            return false;
    }

    int pending = first == FT_CURVE_TAG_CONIC ? SEG_QUAD : SEG_LINE;
    int off_curve = 0;
    struct ba_vec prev = {p[0].x, -p[0].y};
    if (!ba_outline_point(o, prev))
        return false;
    for (int i = 1; i < count; i++) {
        struct ba_vec cur = {p[i].x, -p[i].y};
        switch (FT_CURVE_TAG(tags[i])) {
        case FT_CURVE_TAG_ON:
            if (off_curve == 1 || !ba_outline_seg(o, pending))
                return false;
            pending = SEG_LINE;
            off_curve = 0;
            break;
        case FT_CURVE_TAG_CONIC:
            if (off_curve)
                return false;
            if (pending == SEG_QUAD) {
                struct ba_vec mid = {(prev.x + cur.x) >> 1, (prev.y + cur.y) >> 1};
                if (!ba_outline_seg(o, SEG_QUAD) || !ba_outline_point(o, mid))
                    return false;
            }
            pending = SEG_QUAD;
            break;
        default:
            if (pending == SEG_QUAD || off_curve == 2)
                return false;
            pending = SEG_CUBIC;
            off_curve++;
        }
        if (!ba_outline_point(o, cur))
            return false;
        prev = cur;
    }
    return off_curve != 1 && ba_outline_seg(o, pending | SEG_END);
}

bool ba_outline_from_ft(struct ba_outline *o, const FT_Outline *src)
{
    int first = 0;
    for (int i = 0; i < src->n_contours; i++) {
        int last = src->contours[i];
        if (first > last || last >= src->n_points)
            return false;
        if (last - first >= 2 &&
            !contour_from_ft(o, src->points + first,
                             (const uint8_t *) src->tags + first, last - first + 1))
            return false;
        first = last + 1;
    }
    return true;
}

enum node_type { NODE_MOVE, NODE_MOVE_NC, NODE_LINE, NODE_BEZIER, NODE_SPLINE, NODE_EXTEND };

struct node {
    struct ba_vec p;
    uint8_t type;
};

struct nodes {
    struct node *v;
    int n, cap;
    size_t room;
};

static bool push_node(struct nodes *l, enum node_type type, struct ba_vec p)
{
    if (l->n == l->cap) {
        if (!ba_spare_grow(&l->v, &l->room, (l->n + 1) * sizeof(*l->v), l->n * sizeof(*l->v)))
            return false;
        l->cap = l->room / sizeof(*l->v);
    }
    l->v[l->n++] = (struct node) {p, type};
    return true;
}

static int32_t to_d6(double v)
{
    double r = rint(v * 64);
    return r > INT32_MAX || r < INT32_MIN || isnan(r) ? INT32_MIN : r;
}

// A short number in 1/64, rounded as to_d6() does it. A half never comes up with
// so few digits after the point, so multiplying is exact enough.
static inline bool quick_d6(const char **s, int32_t *out)
{
    static const double places[] = {64, 6.4, 0.64, 0.064, 0.0064, 0.00064, 0.000064};
    const char *p = *s;
    while (*p == ' ')
        p++;
    bool neg = *p == '-';
    p += neg;
    const char *first = p;
    uint32_t n = 0, d;
    while ((d = (uint32_t) (uint8_t) *p - '0') < 10) {
        n = n * 10 + d;
        p++;
    }
    unsigned digits = p - first, after = 0;
    if (*p == '.') {
        const char *dot = ++p;
        while ((d = (uint32_t) (uint8_t) *p - '0') < 10) {
            n = n * 10 + d;
            p++;
        }
        after = p - dot;
    }
    if (digits - 1 > 6 || digits + after > 9 || after > 6 || (*p | 32) == 'e')
        return false;
    int32_t v = after ? (int32_t) (n * places[after] + 0.5) : (int32_t) (n * 64);
    *out = neg ? -v : v;
    *s = p;
    return true;
}

static bool read_point(const char **p, struct ba_vec *out)
{
    const char *q = *p;
    if (quick_d6(&q, &out->x) && quick_d6(&q, &out->y)) {
        *p = q;
        return true;
    }
    const char *next;
    double x = ba_strtod(*p, &next);
    if (next == *p)
        return false;
    *p = next;
    double y = ba_strtod(*p, &next);
    if (next == *p)
        return false;
    *p = next;
    *out = (struct ba_vec) {to_d6(x), to_d6(y)};
    return true;
}

static bool read_points(struct nodes *l, const char **p, enum node_type type, int batch)
{
    struct ba_vec buf[3];
    int have = 0;
    while (read_point(p, &buf[have])) {
        if (++have < batch)
            continue;
        for (int i = 0; i < batch; i++) {
            if (!push_node(l, type, buf[i]))
                return false;
        }
        have = 0;
    }
    return true;
}

static bool read_drawing(struct nodes *l, const char *p, const char *end)
{
    bool m_seen = false, ok = true;
    int spline = -1;
    while (p < end && ok) {
        char cmd = *p++;
        switch (cmd) {
        case 'm':
        case 'n':
            m_seen |= cmd == 'm';
            if (!l->n) {
                struct ba_vec pt;
                if (!read_point(&p, &pt))
                    break;
                if (!m_seen)
                    return false;
                ok = push_node(l, cmd == 'm' ? NODE_MOVE : NODE_MOVE_NC, pt);
            }
            ok = ok && read_points(l, &p, cmd == 'm' ? NODE_MOVE : NODE_MOVE_NC, 1);
            break;
        case 'l':
            if (l->n)
                ok = read_points(l, &p, NODE_LINE, 1);
            break;
        case 'b':
            if (l->n)
                ok = read_points(l, &p, NODE_BEZIER, 3);
            break;
        case 's': {
            if (!l->n)
                break;
            struct ba_vec v[3];
            spline = -1;
            if (!read_point(&p, &v[0]) || !read_point(&p, &v[1]) ||
                !read_point(&p, &v[2]))
                break;
            spline = l->n - 1;
            for (int i = 0; i < 3; i++)
                ok = ok && push_node(l, NODE_SPLINE, v[i]);
            ok = ok && read_points(l, &p, NODE_EXTEND, 1);
            break;
        }
        case 'p':
            if (l->n >= 3)
                ok = read_points(l, &p, NODE_EXTEND, 1);
            break;
        case 'c':
            for (int i = 0; spline >= 0 && i < 3; i++)
                ok = ok && push_node(l, NODE_EXTEND, l->v[spline + i].p);
            spline = -1;
            break;
        }
    }
    return ok;
}

static bool add_curve(struct ba_outline *o, const struct node *n, bool spline,
                      bool started)
{
    struct ba_vec p[4] = {n[0].p, n[1].p, n[2].p, n[3].p};
    if (spline) {
        struct ba_vec d[3];
        for (int i = 0; i < 3; i++) {
            d[i].x = ((int64_t) p[i + 1].x - p[i].x) / 3;
            d[i].y = ((int64_t) p[i + 1].y - p[i].y) / 3;
        }
        p[0].x = p[1].x + ((d[1].x - d[0].x) >> 1);
        p[0].y = p[1].y + ((d[1].y - d[0].y) >> 1);
        p[3].x = p[2].x + ((d[2].x - d[1].x) >> 1);
        p[3].y = p[2].y + ((d[2].y - d[1].y) >> 1);
        p[1].x += d[1].x;
        p[1].y += d[1].y;
        p[2].x -= d[1].x;
        p[2].y -= d[1].y;
    }
    return (started || ba_outline_point(o, p[0])) &&
           ba_outline_point(o, p[1]) && ba_outline_point(o, p[2]) &&
           ba_outline_point(o, p[3]) && ba_outline_seg(o, SEG_CUBIC);
}

bool ba_outline_from_drawing(struct ba_outline *o, struct ba_rect *box,
                             const char *text, size_t len)
{
    struct nodes l = {0};
    if (!read_drawing(&l, text, text + len))
        l.n = 0;

    *box = (struct ba_rect) {0};
    if (l.n)
        *box = (struct ba_rect) {INT_MAX, INT_MAX, INT_MIN, INT_MIN};
    for (int i = 0; i < l.n; i++) {
        struct ba_vec p = l.v[i].p;
        box->x0 = p.x < box->x0 ? p.x : box->x0;
        box->y0 = p.y < box->y0 ? p.y : box->y0;
        box->x1 = p.x > box->x1 ? p.x : box->x1;
        box->y1 = p.y > box->y1 ? p.y : box->y1;
    }

    bool started = false, ok = !l.n || (grow(&o->pts, &o->cap_pts, l.n, sizeof(*o->pts)) &&
                                        grow(&o->segs, &o->cap_segs, l.n, 1));
    struct ba_vec pen = {0, 0};
    for (int i = 0; i < l.n && ok; i++) {
        switch (l.v[i].type) {
        case NODE_MOVE:
            if (started)
                ok = ba_outline_seg(o, SEG_LINE | SEG_END);
            started = false;
            pen = l.v[i].p;
            break;
        case NODE_MOVE_NC:
            pen = l.v[i].p;
            break;
        case NODE_LINE:
            ok = (started || ba_outline_point(o, pen)) &&
                 ba_outline_point(o, l.v[i].p) && ba_outline_seg(o, SEG_LINE);
            started = true;
            break;
        case NODE_BEZIER:
        case NODE_SPLINE:
            ok = add_curve(o, &l.v[i - 1], l.v[i].type == NODE_SPLINE, started);
            started = true;
            i += 2;
            break;
        case NODE_EXTEND:
            ok = add_curve(o, &l.v[i - 3], true, started);
            started = true;
            break;
        }
    }
    if (ok && started)
        ok = ba_outline_seg(o, SEG_LINE | SEG_END);
    if (l.v)
        ba_spare_put((uint8_t *) l.v, l.room);
    if (!ok)
        ba_outline_free(o);
    return ok;
}

bool ba_line_add(struct ba_lines *l, double x0, double y0, double x1, double y1)
{
    if (l->n == l->cap) {
        if (!ba_spare_grow(&l->v, &l->room, (l->n + 1) * sizeof(*l->v), l->n * sizeof(*l->v)))
            return false;
        l->cap = l->room / sizeof(*l->v);
    }
    l->v[l->n++] = (struct ba_line) {x0, y0, x1, y1};
    return true;
}

void ba_lines_free(struct ba_lines *l)
{
    if (l->v)
        ba_spare_put((uint8_t *) l->v, l->room);
    *l = (struct ba_lines) {0};
}

static inline double dist(double x, double y)
{
    return sqrt(x * x + y * y);
}

typedef bool (*emit_fn)(void *ctx, struct ba_dvec p);

static int steps_for(double deviation, double tol)
{
    double n = ceil(sqrt(deviation / tol));
    return n < 1 || isnan(n) ? 1 : n > 256 ? 256 : n;
}

// The deviation is measured after scaling by k.
static bool walk_segment(const struct ba_dvec *p, int kind, struct ba_dvec k, double tol,
                         emit_fn emit, void *ctx)
{
    if (kind == SEG_LINE)
        return emit(ctx, p[1]);

    struct ba_dvec a = {p[0].x - 2 * p[1].x + p[2].x, p[0].y - 2 * p[1].y + p[2].y};
    if (kind == SEG_QUAD) {
        int n = steps_for(dist(a.x * k.x, a.y * k.y) / 4, tol);
        for (int i = 1; i < n; i++) {
            double t = (double) i / n, s = 1 - t;
            struct ba_dvec q = {
                s * s * p[0].x + 2 * s * t * p[1].x + t * t * p[2].x,
                s * s * p[0].y + 2 * s * t * p[1].y + t * t * p[2].y,
            };
            if (!emit(ctx, q))
                return false;
        }
        return emit(ctx, p[2]);
    }

    struct ba_dvec b = {p[1].x - 2 * p[2].x + p[3].x, p[1].y - 2 * p[2].y + p[3].y};
    int n = steps_for(fmax(dist(a.x * k.x, a.y * k.y), dist(b.x * k.x, b.y * k.y)) * 0.75, tol);
    for (int i = 1; i < n; i++) {
        double t = (double) i / n, s = 1 - t;
        double w0 = s * s * s, w1 = 3 * s * s * t, w2 = 3 * s * t * t, w3 = t * t * t;
        struct ba_dvec q = {
            w0 * p[0].x + w1 * p[1].x + w2 * p[2].x + w3 * p[3].x,
            w0 * p[0].y + w1 * p[1].y + w2 * p[2].y + w3 * p[3].y,
        };
        if (!emit(ctx, q))
            return false;
    }
    return emit(ctx, p[3]);
}

bool ba_walk(const struct ba_dvec *p, int kind, double tol, ba_emit emit, void *ctx)
{
    return walk_segment(p, kind, (struct ba_dvec) {1, 1}, tol, emit, ctx);
}

struct line_sink {
    struct ba_lines *lines;
    struct ba_dvec last;
};

static bool emit_line(void *ctx, struct ba_dvec p)
{
    struct line_sink *s = ctx;
    bool ok = ba_line_add(s->lines, s->last.x, s->last.y, p.x, p.y);
    s->last = p;
    return ok;
}

static bool project(struct ba_vec p, double m[3][3], struct ba_dvec *out)
{
    double z = m[2][0] * p.x + m[2][1] * p.y + m[2][2];
    double w = 1 / (z > 0.1 ? z : 0.1);
    out->x = (m[0][0] * p.x + m[0][1] * p.y + m[0][2]) * w;
    out->y = (m[1][0] * p.x + m[1][1] * p.y + m[1][2]) * w;
    return fabs(out->x) < BA_COORD_MAX && fabs(out->y) < BA_COORD_MAX;
}

bool ba_flatten(struct ba_lines *l, const struct ba_outline *o,
                double m[3][3], double tol)
{
    int first = 0, at = 0;
    struct line_sink sink = {.lines = l};
    struct ba_dvec start = {0}, p[4];
    for (int i = 0; i < o->n_segs; i++) {
        int kind = o->segs[i] & SEG_COUNT;
        if (at == first) {
            if (!project(o->pts[at], m, &start))
                return false;
            sink.last = start;
        }
        p[0] = sink.last;
        bool end = o->segs[i] & SEG_END;
        for (int k = 1; k <= kind; k++) {
            if (end && k == kind)
                p[k] = start;
            else if (!project(o->pts[at + k], m, &p[k]))
                return false;
        }
        if (!walk_segment(p, kind, (struct ba_dvec) {1, 1}, tol, emit_line, &sink))
            return false;
        at += kind;
        if (end)
            first = at;
    }
    return true;
}

struct poly {
    struct ba_dvec *v;
    int n, cap;
    double min_len;
    bool oom;
};

static bool emit_poly(void *ctx, struct ba_dvec p)
{
    struct poly *poly = ctx;
    if (poly->n) {
        struct ba_dvec q = poly->v[poly->n - 1];
        if (dist(p.x - q.x, p.y - q.y) < poly->min_len)
            return true;
    }
    if (!grow(&poly->v, &poly->cap, poly->n + 1, sizeof(*poly->v)))
        return false;
    poly->v[poly->n++] = p;
    return true;
}

// Rounds halves to even, below 1 << 31 only.
static inline int32_t round_small(double v)
{
    int64_t bits;
    v += 6755399441055744.0;
    memcpy(&bits, &v, sizeof(bits));
    return bits;
}

struct stroker {
    struct ba_outline *out;
    double bx, by;
    double arc_step;
    int first;
};

static bool offset_point(struct stroker *s, struct ba_dvec p, double nx, double ny)
{
    double x = (p.x + nx) * s->bx, y = (p.y + ny) * s->by;
    if (!(fabs(x) < BA_COORD_MAX && fabs(y) < BA_COORD_MAX))
        return false;
    return ba_outline_point(s->out, (struct ba_vec) {round_small(x), round_small(y)});
}

static bool close_poly(struct stroker *s)
{
    int n = s->out->n_pts - s->first;
    for (int i = 0; i < n; i++) {
        if (!ba_outline_seg(s->out, i == n - 1 ? SEG_LINE | SEG_END : SEG_LINE))
            return false;
    }
    s->first = s->out->n_pts;
    return true;
}

static bool arc(struct stroker *s, struct ba_dvec p, struct ba_dvec n, double angle)
{
    int steps = ceil(fabs(angle) / s->arc_step);
    double c = steps ? cos(angle / steps) : 1, d = steps ? sin(angle / steps) : 0;
    for (int i = 0; i <= steps; i++) {
        if (!offset_point(s, p, n.x, n.y))
            return false;
        n = (struct ba_dvec) {n.x * c - n.y * d, n.x * d + n.y * c};
    }
    return true;
}

static bool join(struct stroker *s, struct ba_dvec p, struct ba_dvec n0,
                 struct ba_dvec n1, double room, bool left)
{
    double c = n0.x * n1.x + n0.y * n1.y;
    double d = n0.x * n1.y - n0.y * n1.x;
    double half = fabs(d) / (1 + c);
    bool outer = left ? d < 0 : d > 0 || (d == 0 && c < 0);
    bool gentle = c > 0 && half * half < s->arc_step * s->arc_step / 4;
    if (gentle && (outer || half < room))
        return offset_point(s, p, (n0.x + n1.x) / (1 + c), (n0.y + n1.y) / (1 + c));
    if (outer)
        return arc(s, p, n0, atan2(d, c));
    return offset_point(s, p, n0.x, n0.y) && offset_point(s, p, 0, 0) &&
           offset_point(s, p, n1.x, n1.y);
}

static bool stroke_side(struct stroker *s, const struct poly *poly, bool left)
{
    double sign = left ? -1 : 1;
    int n = poly->n;
    for (int i = 0; i < n; i++) {
        struct ba_dvec a = poly->v[(i + n - 1) % n], b = poly->v[i];
        struct ba_dvec c = poly->v[(i + 1) % n];
        double l0 = dist(b.x - a.x, b.y - a.y), l1 = dist(c.x - b.x, c.y - b.y);
        struct ba_dvec n0 = {sign * (b.y - a.y) / l0, sign * (a.x - b.x) / l0};
        struct ba_dvec n1 = {sign * (c.y - b.y) / l1, sign * (b.x - c.x) / l1};
        if (!join(s, b, n0, n1, fmin(l0, l1) / 2, left))
            return false;
    }
    return close_poly(s);
}

static bool stroke_contour(struct ba_outline out[2], struct poly *poly,
                           double bx, double by, double arc_step, int turn)
{
    while (poly->n > 1) {
        struct ba_dvec a = poly->v[0], b = poly->v[poly->n - 1];
        if (dist(a.x - b.x, a.y - b.y) >= poly->min_len)
            break;
        poly->n--;
    }
    if (!poly->n)
        return true;

    struct stroker s = {&out[0], bx, by, arc_step, out[0].n_pts};
    if (poly->n == 1) {
        if (!arc(&s, poly->v[0], (struct ba_dvec) {1, 0}, 2 * M_PI))
            return false;
        s.out->n_pts--;
        return close_poly(&s);
    }
    if (turn >= 0 && !stroke_side(&s, poly, false))
        return false;
    if (turn > 0)
        return true;
    s.out = &out[1];
    s.first = out[1].n_pts;
    return stroke_side(&s, poly, true);
}

int ba_outline_turn(const struct ba_outline *o)
{
    int n = o->n_pts, turn = 0, flips_x = 0, flips_y = 0;
    for (int i = 0; i < o->n_segs; i++) {
        if ((o->segs[i] & SEG_END) && i != o->n_segs - 1)
            return 0;
    }
    if (n < 3)
        return 0;
    struct ba_dvec last = {0}, first = {0};
    for (int i = 0; i <= n; i++) {
        struct ba_vec a = o->pts[i % n], b = o->pts[(i + 1) % n];
        struct ba_dvec d = {(double) b.x - a.x, (double) b.y - a.y};
        if (i == n)
            d = first;
        if (!d.x && !d.y)
            continue;
        if (!first.x && !first.y)
            last = first = d;
        double cross = last.x * d.y - last.y * d.x;
        int side = (cross > 0) - (cross < 0);
        if (side * turn < 0 || (!side && last.x * d.x + last.y * d.y < 0))
            return 0;
        turn = side ? side : turn;
        flips_x += (last.x < 0) != (d.x < 0);
        flips_y += (last.y < 0) != (d.y < 0);
        last = d;
    }
    return flips_x <= 2 && flips_y <= 2 ? turn : 0;
}

static double turned(const struct ba_vec *p, int n)
{
    struct ba_dvec last = {0}, first = {0};
    double sum = 0;
    for (int i = 0; i <= n; i++) {
        struct ba_vec a = p[i % n], b = p[(i + 1) % n];
        struct ba_dvec d = {(double) b.x - a.x, (double) b.y - a.y};
        if (i == n)
            d = first;
        if (!d.x && !d.y)
            continue;
        if (first.x || first.y)
            sum += atan2(last.x * d.y - last.y * d.x, last.x * d.x + last.y * d.y);
        else
            first = d;
        last = d;
    }
    return sum;
}

int ba_outline_way(const struct ba_outline *o)
{
    int at = 0, n = 0, way = 0;
    for (int i = 0; i < o->n_segs; i++) {
        n += o->segs[i] & SEG_COUNT;
        if (!(o->segs[i] & SEG_END))
            continue;
        double sum = n > 2 ? turned(o->pts + at, n) : 0;
        int one = fabs(sum - 2 * M_PI) < 0.01 ? 1 : fabs(sum + 2 * M_PI) < 0.01 ? -1 : 0;
        if (!one || one == -way)
            return 0;
        way = one;
        at += n;
        n = 0;
    }
    return n ? 0 : way;
}

bool ba_stroke(struct ba_outline out[2], const struct ba_outline *src,
               double sx, double sy, double bx, double by, double tol, int turn)
{
    bx = fmax(bx, tol);
    by = fmax(by, tol);
    double rel = tol / fmax(bx, by);
    double arc_step = 2 * acos(1 - fmin(rel, 0.5));
    struct poly poly = {.min_len = rel};
    int at = 0;
    bool fresh = true, ok = true;
    struct ba_dvec start = {0}, p[4];
    for (int i = 0; i < src->n_segs && ok; i++) {
        int kind = src->segs[i] & SEG_COUNT;
        bool end = src->segs[i] & SEG_END;
        if (fresh) {
            start = (struct ba_dvec) {src->pts[at].x * sx / bx, src->pts[at].y * sy / by};
            p[0] = start;
            ok = emit_poly(&poly, start);
            fresh = false;
        }
        for (int k = 1; k <= kind; k++) {
            if (end && k == kind)
                p[k] = start;
            else
                p[k] = (struct ba_dvec) {src->pts[at + k].x * sx / bx,
                                         src->pts[at + k].y * sy / by};
        }
        ok = ok && walk_segment(p, kind, (struct ba_dvec) {bx, by}, tol, emit_poly, &poly);
        p[0] = p[kind];
        at += kind;
        if (end) {
            ok = ok && stroke_contour(out, &poly, bx, by, arc_step, turn);
            poly.n = 0;
            fresh = true;
        }
    }
    ba_crumb_free(poly.v);
    if (!ok) {
        ba_outline_free(&out[0]);
        ba_outline_free(&out[1]);
    }
    return ok;
}
