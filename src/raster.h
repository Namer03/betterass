#pragma once

#include "outline.h"

struct ba_sketch;

struct ba_bitmap {
    uint8_t *px;
    int x, y, w, h, stride;
    size_t room;
    struct ba_sketch *sketch;
    int part;
    uint64_t serial;    // new for each bitmap of the process
    uint8_t *flat;      // 16x16 blocks from the top left: 0 blank, 1 all 255, 2 other; or NULL
    int flat_cols;
    bool hollow;        // long runs of flat blocks are not written, see ba_bitmap_fill()
    int by;             // 2 or 4: the pixels are of a picture that much smaller and one of
                        // its pixels less on each side; w, h and the map are of the large one
    size_t flat_room;   // then the map is not with them
    const uint8_t *cells;   // before the blur: what 8x8 pixels hold, see resolve_lean()
    int cell_cols;
};

struct ba_path {
    float *x, *y;
    int *end;
    int n, cap, n_ends, cap_ends;
};

struct ba_soft {
    double var_x, var_y;
    int level_x, level_y, passes;
    bool on;
    bool quad;          // the last two levels are undone in one step
};

struct ba_plane {
    uint16_t *px;
    size_t size;
    int w, h, stride;
};

struct ba_scratch {
    bool hollow;        // may leave them out
    bool small;         // may leave the last enlarging out
    bool lean;          // a blur follows that looks at cells
    uint8_t *lean_mem;
    size_t n_lean;
    uint8_t *cells;
    size_t n_cells;
    struct ba_path path;
    float *acc;
    uint8_t *hit;
    size_t n_acc, n_hit;
    struct ba_plane planes[2];
    uint16_t *blank;
    size_t n_blank;
    uint16_t *ring;
    float *pts, *bounds;
    int cap_pts, cap_bounds;
};

void ba_path_free(struct ba_path *p);
bool ba_path_room(struct ba_path *p, int points, int ends);
bool ba_path_lines(struct ba_path *out, const struct ba_outline *o);
bool ba_path_simplify(struct ba_path *out, const struct ba_outline *o, double scale, bool quick);
// The outline moved and scaled by m, for pictures of `crop` only: what lies on one side of
// it becomes a straight line, which changes nothing inside.
bool ba_path_near(struct ba_path *out, const struct ba_outline *o, double m[3][3], double tol,
                  const struct ba_rect *crop);
bool ba_path_add(struct ba_path *out, const struct ba_path *p, double m[3][3]);
void ba_bitmap_fill(const struct ba_bitmap *b);
void ba_scratch_free(struct ba_scratch *s);

static inline bool ba_bitmap_empty(const struct ba_bitmap *b)
{
    return !b->px && !b->sketch;
}

bool ba_bitmap_alloc(struct ba_bitmap *b, int x, int y, int w, int h);
// With room for a map; ba_bitmap_classify() makes it from the pixels.
bool ba_bitmap_alloc_map(struct ba_bitmap *b, int x, int y, int w, int h);
void ba_bitmap_classify(struct ba_bitmap *b);
void ba_bitmap_free(struct ba_bitmap *b);
struct ba_soft ba_soft(double var_x, double var_y, int be, bool brief);
struct ba_rect ba_soft_crop(struct ba_rect crop, const struct ba_soft *soft);
bool ba_raster_soft(struct ba_scratch *s, struct ba_bitmap *b, struct ba_rect crop,
                    const struct ba_soft *soft);
void ba_path_bounds(const struct ba_path *p, float box[4]);
bool ba_raster(struct ba_scratch *s, struct ba_bitmap *b, struct ba_rect crop);
// For ba_bitmap_mul() as `clip`: with a map, and hollow.
bool ba_raster_clip(struct ba_scratch *s, struct ba_bitmap *b, struct ba_rect crop);
bool ba_bitmap_within(const struct ba_bitmap *a, const struct ba_bitmap *b, int slack);
void ba_bitmap_max(struct ba_bitmap *dst, const struct ba_bitmap *src);
bool ba_bitmap_join(struct ba_bitmap *a, struct ba_bitmap *b);
void ba_bitmap_cut(struct ba_bitmap *dst, const struct ba_bitmap *hole);
bool ba_bitmap_shift(struct ba_bitmap *out, const struct ba_bitmap *src, double dx, double dy);
bool ba_bitmap_mul(struct ba_bitmap *out, const struct ba_bitmap *a,
                   const struct ba_bitmap *clip, int dx, int dy, bool inverse);
// The same in two parts, both with a map: `soft` is what the clip leaves alone, with `by` if
// `a` has it, else with the pixels of `a`, which stay its own. `cut` is as large as the
// result and is the rest. A block that is in the other one is 3 in the map.
bool ba_bitmap_split(struct ba_scratch *s, struct ba_bitmap *soft, struct ba_bitmap *cut,
                         const struct ba_bitmap *a, const struct ba_bitmap *clip, int dx, int dy,
                         bool inverse);
void ba_split_free(struct ba_bitmap *soft, struct ba_bitmap *cut);
bool ba_bitmap_blur(struct ba_scratch *s, struct ba_bitmap *b, const struct ba_soft *soft);
