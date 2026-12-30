#pragma once

#include "raster.h"

struct ba_stamp {
    uint16_t *px;
    int w, h, state;
    float x, y, scale;
};

enum {
    STAMP_NONE, STAMP_BUSY, STAMP_READY,
};

struct ba_cast {
    const struct ba_stamp *stamp;
    double m[3][3];
    struct ba_rect box;
};

double ba_stamp_scale(const double m[3][3], const float box[4], const struct ba_soft *soft,
                      int points);
bool ba_stamp_make(struct ba_scratch *s, struct ba_stamp *t, const struct ba_path *p,
                   const float box[4], double scale);
void ba_stamp_free(struct ba_stamp *t);
bool ba_stamp_aim(struct ba_cast *c, const struct ba_stamp *t, const double m[3][3],
                  const float box[4], struct ba_soft *soft);
bool ba_stamp_fits(const double m[3][3], const float box[4], double bend, double *sx, double *sy);
bool ba_stamp_pack(struct ba_stamp *t, const struct ba_bitmap *b, double scale);
bool ba_stamp_place(struct ba_cast *c, const struct ba_stamp *t, const double m[3][3]);
struct ba_rect ba_stamp_box(const struct ba_cast *casts, int n, struct ba_rect crop);
bool ba_stamp_draw(struct ba_bitmap *out, const struct ba_cast *casts, int n,
                   struct ba_rect crop, bool map);
