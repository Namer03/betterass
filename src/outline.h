#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <ft2build.h>
#include FT_OUTLINE_H

#define BA_COORD_MAX ((1 << 28) - 1)

enum {
    SEG_LINE = 1,
    SEG_QUAD = 2,
    SEG_CUBIC = 3,
    SEG_COUNT = 3,
    SEG_END = 4,
};

struct ba_vec {
    int32_t x, y;
};

struct ba_dvec {
    double x, y;
};

struct ba_rect {
    int32_t x0, y0, x1, y1;
};

static inline struct ba_rect meet(struct ba_rect a, struct ba_rect b)
{
    struct ba_rect o = {
        .x0 = a.x0 > b.x0 ? a.x0 : b.x0, .y0 = a.y0 > b.y0 ? a.y0 : b.y0,
        .x1 = a.x1 < b.x1 ? a.x1 : b.x1, .y1 = a.y1 < b.y1 ? a.y1 : b.y1,
    };
    if (o.y0 >= o.y1)
        o.x1 = o.x0;
    return o;
}

static inline bool covers(const struct ba_rect *a, const struct ba_rect *b)
{
    return a->x0 <= b->x0 && a->y0 <= b->y0 && a->x1 >= b->x1 && a->y1 >= b->y1;
}

struct ba_outline {
    struct ba_vec *pts;
    uint8_t *segs;
    int n_pts, n_segs;
    int cap_pts, cap_segs;
};

struct ba_line {
    float x0, y0, x1, y1;
};

struct ba_lines {
    struct ba_line *v;
    int n, cap;
    size_t room;
};

bool ba_outline_point(struct ba_outline *o, struct ba_vec p);
bool ba_outline_seg(struct ba_outline *o, uint8_t seg);
bool ba_outline_rect(struct ba_outline *o, int x0, int y0, int x1, int y1);
bool ba_outline_from_ft(struct ba_outline *o, const FT_Outline *src);
bool ba_outline_from_drawing(struct ba_outline *o, struct ba_rect *box,
                             const char *text, size_t len);
bool ba_outline_rotate90(struct ba_outline *o, int32_t dx, int32_t dy);
struct ba_rect ba_outline_cbox(const struct ba_outline *o);
void ba_outline_free(struct ba_outline *o);

void ba_lines_free(struct ba_lines *l);
bool ba_line_add(struct ba_lines *l, double x0, double y0, double x1, double y1);
typedef bool (*ba_emit)(void *ctx, struct ba_dvec p);
// Hands on the points after the first one.
bool ba_walk(const struct ba_dvec *p, int kind, double tol, ba_emit emit, void *ctx);
bool ba_flatten(struct ba_lines *l, const struct ba_outline *o,
                double m[3][3], double tol);
int ba_outline_turn(const struct ba_outline *o);
// 1 or -1 if each contour goes round once and all the same way: no holes, no loops. Then the
// border's outer side covers its inner side, however wide it is.
int ba_outline_way(const struct ba_outline *o);
bool ba_stroke(struct ba_outline out[2], const struct ba_outline *src,
               double sx, double sy, double bx, double by, double tol, int turn);
