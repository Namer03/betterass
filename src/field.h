#ifndef BA_FIELD_H
#define BA_FIELD_H

#include "raster.h"

// How far each pixel is from the edge of a shape, in 1/64 of a pixel, less than 0 inside.
// Any round border of the shape is then one comparison a pixel, however many there are.
struct ba_field {
    int16_t *d;
    size_t room;
    int x, y, w, h, stride;
    struct ba_bitmap shape;     // without any border
};

// Of s->path. Only what is up to `reach` pixels away has to be right.
bool ba_field_make(struct ba_scratch *s, struct ba_field *f, double reach);
void ba_field_free(struct ba_field *f);
struct ba_rect ba_field_box(const struct ba_field *f, double r, struct ba_rect crop);
// Adds the shape with a border of r pixels to b, which holds all of ba_field_box().
void ba_field_draw(struct ba_bitmap *b, const struct ba_field *f, double r, struct ba_rect crop);

#endif
