#pragma once

#include <math.h>

#include "font.h"
#include "map.h"
#include "pool.h"
#include "field.h"
#include "raster.h"
#include "stamp.h"
#include "sheet.h"
#include "sketch.h"

#define LONG_TEXT 512   // drawings, and most of those are cut anew for each frame
#define LONG_LINE 128   // points: the same of what is made from them

#define BA_VEC(type) struct { type *v; int n, cap; }

enum ba_effect { FX_NONE, FX_K, FX_KF, FX_KO };

enum {
    EVT_POSITIONED = 1,
    EVT_HSCROLL = 2,
    EVT_VSCROLL = 4,
};

enum {
    MASK_BORDER = 1,
    MASK_SHADOW = 2,
    MASK_BOX = 4,
    MASK_FILL_IN_SHADOW = 8,
    MASK_FILL_IN_BORDER = 16,
};

struct ba_look {
    struct ba_font *font;
    double font_size, scale_x, scale_y, hspacing;
    double border_x, border_y, shadow_x, shadow_y;
    double frx, fry, frz, fax, fay, blur;
    uint32_t c[4];
    int be, border_style, bold, italic, deco;
    int fade;
};

struct ba_shape {
    struct ba_outline o;
    struct ba_rect box;
    int32_t advance, asc, desc;
    uint32_t id;
    bool valid;
    signed char way;    // of all contours of a glyph without holes, see ba_outline_way()
};

struct ba_stroke {
    int tol;
    bool brief;         // of an outline that changes with each frame
    struct ba_outline o[2];
    const struct ba_shape *src;
    double sx, sy, bx, by;
    uint32_t id;
    bool ready;
};

struct ba_glyph {
    struct ba_shape *shape;
    int32_t ox, oy, ax, ay;
    int32_t x, y;
};

struct ba_cell {
    uint32_t cp;
    int look, drawing;
    int face, glyph, run;
    hb_script_t script;
    bool skip, trimmed, run_start, reset;
    uint8_t brk;
    uint8_t effect;
    int32_t timing, skip_timing;
    struct ba_shape *shape;
    double sx, sy, dy;
    int first, n;
    int32_t adv_x, adv_y, x, y;
    int32_t asc, desc, x0, x1, hsp;
};

struct ba_drawing {
    const char *text;
    int len, scale;
    double pbo;
};

struct ba_dline {
    double asc, desc;
};

#define BA_STAMPS 4

struct ba_lod {
    struct ba_path path;
    const struct ba_outline *src;
    double scale;
    float box[4];
    struct ba_stamp stamps[BA_STAMPS];
    size_t *held;
    int uses;
    bool ready;
    bool quick;         // see ba_path_simplify()
    bool plain;         // of lines and used once: not worth thinning
};

struct ba_letter_key {
    uint32_t shape, stroke;
    int size, blur_x, blur_y;
};

struct ba_spread {
    bool known;
    int blur_x, blur_y, be;
    double sx, sy;
};

struct ba_letter {
    struct ba_stamp stamp;
    struct ba_sketch *sketch;
    double scale, var_x, var_y;
    const struct ba_stroke *stroke;
    struct ba_lod *lod[2];
};

#define BA_MOST_CASTS 16

struct ba_glow {            // the distances for all faint borders of a glyph
    struct ba_field f;
    struct ba_lod *lod;     // only good in the frame it was set
    double m[3][3];
    int want, made;         // the widest border, whole pixels
    int queued;
};

struct ba_item {
    struct ba_shape *shape;
    struct ba_stroke *stroke;
    struct ba_lod *lod, *edge_lod[2];
    struct ba_letter *letter[2];
    struct ba_glow *glow;
    double round;           // pixels; a faint border, from glow instead of stroke
    struct ba_letter_key key[2];
    double fill[3][3], edge[3][3];
};

struct ba_area {
    struct ba_rect need, have;
    uint32_t asked;
};

struct ba_mask {
    struct ba_bitmap fill, border, shadow;
    struct ba_sketch *sketch;
    uint32_t id;
    bool ready, shadow_is_border, shadow_is_fill;
    bool small;         // may be left to the caller to enlarge
    struct ba_area area;
    int shadow_dx, shadow_dy;
};

struct ba_image {
    ASS_Image img;      // first: the API gets a pointer to it
    uint64_t id, key;
    const uint8_t *flat;
    int flat_cols, x, y;
    const struct ba_bitmap *of;
    int by, w, h;       // of a small one
};

struct ba_rim {
    struct ba_bitmap b;
};

struct ba_filter {
    int flags, be, blur_x, blur_y, shadow_x, shadow_y, brief;
};

struct ba_draw {
    const struct ba_item *items;
    int first, n;
    bool fresh;
    struct ba_filter filter;
    uint32_t c[4];
    int effect, brk;
    int look, want;
    bool reset;
    int x, y;
    struct ba_rect crop, box;
    struct ba_mask *mask;
    struct ba_rim *rim;
    int rim_x, rim_y;
    bool fresh_rim, cast, moves;
};

struct ba_clip_mask {
    struct ba_bitmap b;
    const struct ba_outline *src;   // only good in the frame it was set
    double m[3][3], tol;
    struct ba_rect crop;
    uint32_t id;
    bool ready, queued;
};

struct ba_clipped {
    struct ba_bitmap b, cut;    // cut: see ba_bitmap_split()
    const struct ba_bitmap *src;
    const struct ba_clip_mask *clip;
    int dx, dy;
    bool inverse, whole, ready;
};

struct ba_sprite {
    ASS_Event *event;
    int first, n;
    struct ba_rect clip;
    bool clip_inverse, vclip_inverse, background;
    struct ba_clip_mask *vclip;
    int left, top, width, height, shift;
    int dir;
    bool collides, varies;
    uint32_t back_color;
    int back_x, back_y;
    struct ba_sheet *sheet;
    double sheet_x, sheet_y, cell_w, cell_h;
};

struct ba_mark {
    struct ba_sketch *sketch;
    int part, x, y;
};

struct ba_picture {
    ASS_Picture pic;
    struct ba_sheet *sheet;
};

enum ba_scroll { SCROLL_LR, SCROLL_RL, SCROLL_TB, SCROLL_BT };

struct ba_pose {
    double pos_x, pos_y, org_x, org_y;
    double screen_x, screen_y, border_x, border_y, blur_x, blur_y;
    double scroll_shift;
    const char *vclip;
    int vclip_len, vclip_scale;
    int clip[4];
    int scroll_y0, scroll_y1;
    int evt, wrap, alignment, encoding;
};

struct ba_kept {
    ASS_Event event;
    struct ba_program **prog;
    struct ba_sprite sprite;
    struct ba_draw *draws;
    BA_VEC(struct ba_look) looks;
    struct ba_pose pose;
    int cap;
    long long from, until;
    uint32_t used, seen;
    bool live, posed;
};

struct ba_settings {
    int frame_w, frame_h, storage_w, storage_h;
    int left, right, top, bottom;
    int use_margins;
    double font_scale, line_spacing, line_position, par;
    ASS_Hinting hinting;
    ASS_ShapingLevel shaper;
    int overrides;
};

struct ba_pending {
    int layer, order, event;
    int desk, sprite;
};

struct ba_desk {
    ASS_Renderer *r;
    bool ahead;
    hb_buffer_t *hb;
    BA_VEC(struct ba_look) looks;
    BA_VEC(struct ba_cell) cells;
    BA_VEC(struct ba_drawing) drawings;
    BA_VEC(struct ba_glyph) glyphs;
    BA_VEC(struct ba_dline) lines;
    BA_VEC(uint32_t) text;
    BA_VEC(int8_t) levels;
    BA_VEC(uint32_t) bidi;
    BA_VEC(int) order;
    BA_VEC(char) breaks;
    BA_VEC(char) key;
    BA_VEC(char) rim_key;
    struct {
        const char *family;
        int len, bold, italic;
        uint32_t frame;
        struct ba_font *font;
    } last_font;

    BA_VEC(struct ba_item) items;
    BA_VEC(struct ba_draw) draws;
    BA_VEC(struct ba_sprite) sprites;
    BA_VEC(struct ba_stroke *) stroke_jobs;
    BA_VEC(struct ba_lod *) lod_jobs;
    BA_VEC(struct ba_letter *) letter_jobs;
    BA_VEC(struct ba_glow *) glow_jobs;
    struct ba_spread spread;
};

struct ass_renderer {
    ASS_Library *lib;
    FT_Library ft;
    struct ba_fonts *fonts;
    struct ba_settings set;
    ASS_Style user_style;
    char *default_family, *default_path;

    int width, height, content_w, content_h;
    double fit_w, fit_h, par;

    ASS_Track *track;
    long long now, step;     // step: since the frame before, 0 if that was no step on
    uint32_t frame;
    uint32_t next_id;

    struct ba_map glows, shapes, strokes, lods, shaped, masks, rims, clips, clipped, fonts_by_name, glyph_ids, programs, letters;
    size_t mask_limit, mask_bytes, stamp_bytes;
    uint32_t shape_limit;
    bool stale, stale_fonts;
    int n_library_fonts;

    struct ba_pool *pool;
    struct ba_scratch *scratch;
    int n_scratch;
    int threads, pool_threads;

    struct ba_desk *desks;
    int n_desks;
    BA_VEC(struct ba_pending) pending;

    BA_VEC(struct ba_draw) draws;
    BA_VEC(struct ba_sprite) sprites;
    BA_VEC(struct ba_stroke *) stroke_jobs;
    BA_VEC(struct ba_lod *) lod_jobs;
    BA_VEC(struct ba_letter *) letter_jobs;
    BA_VEC(struct ba_glow *) glow_jobs;
    BA_VEC(int) mask_jobs, rim_jobs;
    BA_VEC(struct ba_clip_mask *) clip_jobs;
    BA_VEC(struct ba_clipped *) cut_jobs;
    BA_VEC(int) active;

    BA_VEC(struct ba_image) images[2];
    BA_VEC(struct ba_mark) marks[2];
    bool want_scene, fast;
    ASS_Scene *scene;
    int cur_images;
    BA_VEC(struct ba_picture) pictures[2];
    bool want_pictures;
    uint8_t *solid;
    size_t solid_size;
    bool forget;

    BA_VEC(struct ba_kept *) kept;
    int kept_cursor;
    uint64_t kept_for, config;
    uint32_t trimmed;

    uint64_t ahead_for;
    int ahead_at, ahead_done, ahead_share;
    double ahead_until, idle_until, frame_ms, usual_ms;
    bool stateless, history_dependent, idle_half, hollow, small;
    unsigned round;
    BA_VEC(struct render_priv) slots;
    BA_VEC(ASS_Placement) given;
};

struct ba_eval {
    ASS_Renderer *r;
    struct ba_desk *desk;
    ASS_Event *event;
    const struct ba_program *prog;
    long long now;
    ASS_Style *style, mixed;
    struct ba_look look;
    const char *family;
    int family_len;

    int evt, wrap, alignment, justify, encoding;
    bool explicit, font_scaled, aligned, faded, has_origin, collides;
    double pos_x, pos_y, org_x, org_y;
    double speed_x, speed_y;    // of \move, script units per ms
    int clip[4];
    bool clip_inverse, vclip_inverse;
    const char *vclip;
    int vclip_len, vclip_scale;
    int drawing_scale;
    double pbo;
    int effect;
    int32_t timing, skip_timing;
    bool reset;
    long long until, hidden_until;

    enum ba_scroll scroll;
    double scroll_shift;
    int scroll_y0, scroll_y1;

    double screen_x, screen_y, border_x, border_y, blur_x, blur_y;
};

bool ba_vec_reserve(void *vec, int n, size_t size);
#define ba_push(vec) ((vec)->n < (vec)->cap || \
                      ba_vec_reserve(vec, (vec)->n + 1, sizeof(*(vec)->v)) ? \
                      &(vec)->v[(vec)->n++] : NULL)

static inline uint32_t ba_new_id(ASS_Renderer *r)
{
    return __atomic_add_fetch(&r->next_id, 1, __ATOMIC_RELAXED);
}

static inline int ba_notch(double v, int steps, double up)
{
    int e;
    double m = 2 * frexp(v, &e);
    return (e - 1) * steps + (int) ((m - 1) * steps + up);
}

static inline double ba_notch_value(int notch, int steps)
{
    int e = notch >= 0 ? notch / steps : -((steps - 1 - notch) / steps);
    return ldexp(1 + (double) (notch - e * steps) / steps, e);
}

static inline int32_t ba_d6(double v)
{
    return lrint(v * 64);
}

static inline uint32_t ba_fade(uint32_t c, int fade)
{
    if (fade <= 0)
        return c;
    uint32_t a = c & 0xff, b = fade;
    return (c & 0xffffff00) | (uint8_t) (a - ((uint64_t) a * b + 0x7f) / 0xff + b);
}

static inline void ba_steady(struct ba_eval *s, long long until)
{
    until += s->event->Start;
    s->until = until < s->until ? until : s->until;
}

static inline void ba_unsteady(struct ba_eval *s)
{
    s->until = s->r->now;
}

struct ba_vec ba_layout_res(const ASS_Renderer *r);
bool ba_eval_event(struct ba_eval *s, struct ba_desk *desk, ASS_Event *event,
                   const struct ba_program *prog);
bool ba_layout_event(struct ba_eval *s);
bool ba_repaint(struct ba_draw *w, const struct ba_look *looks);
bool ba_letters_fit(struct ba_desk *desk, struct ba_item *items, const struct ba_draw *w);
void ba_find_letters(struct ba_desk *desk, struct ba_item *items, const struct ba_draw *w);
void ba_letter_job(void *ctx, int i, int worker);
void ba_print_letters(struct ba_sketch *k, struct ba_bitmap *out, const struct ba_draw *d,
                      bool border);
struct ba_bitmap ba_layer_area(const struct ba_layer *l, struct ba_rect at);
struct ba_rect ba_join_rects(struct ba_rect a, struct ba_rect b);
bool ba_cast_letters(struct ba_bitmap *out, const struct ba_draw *d, bool border);
void ba_letter_drop(void *v);
size_t ba_letter_size(const void *v);
void ba_pick_lods(struct ba_desk *desk, struct ba_item *items, const struct ba_draw *w);
void ba_fit_masks(ASS_Renderer *r);
struct ba_pose ba_pose_of(const struct ba_eval *s);

struct ba_shape *ba_drawing_shape(struct ba_desk *desk, const char *text, int len);
struct ba_lod *ba_find_lod(struct ba_desk *desk, uint32_t id, int side,
                           const struct ba_outline *src, double scale, bool plain);
void ba_run_shape_jobs(ASS_Renderer *r);
void ba_run_jobs(ASS_Renderer *r);
struct ba_clipped *ba_clip_bitmap(ASS_Renderer *r, const struct ba_bitmap *src, uint64_t id,
                                  const struct ba_clip_mask *clip, int dx, int dy,
                                  bool inverse, bool whole);
// Nothing but the frame and the clip shape cuts this off.
bool ba_only_vclip(const ASS_Renderer *r, const struct ba_sprite *sp, const struct ba_draw *d);
void ba_run_clip_masks(ASS_Renderer *r);
void ba_run_clips(ASS_Renderer *r);
void ba_mask_maps(ASS_Renderer *r);
