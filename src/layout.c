#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <fribidi.h>
#ifdef BA_UNIBREAK
#include <linebreak.h>
#endif

#include "crumb.h"
#include "num.h"
#include "render.h"

#define STROKE_UNIT 16
#define MIN_Z (1.0 / 16)
#define BRIEF_EVENT 100
#define BORDER_STEPS 12
#define FAINT 0xf0         // transparency from which at most 6% is seen
#define CROP_GRID 64
#define WORTH_CROP 0.75
#define SIGMA_STEPS 4
#define SMALL_ENOUGH 0.125
#define FLYING 16

static inline double lesser(double a, double b)
{
    return a < b ? a : b;
}

static inline double greater(double a, double b)
{
    return a > b ? a : b;
}

struct shaped_glyph {
    uint32_t id;
    int cluster;
    int32_t ox, oy, ax, ay;
};

struct shaped {
    struct shaped_glyph *v;
    int n;
};

struct sizing {
    int look;
    double size, sx, sy, fix;
    int32_t hsp;
};

struct layout {
    ASS_Renderer *r;
    struct ba_desk *desk;
    struct ba_eval *s;
    struct ba_cell *cells;
    int n;
    bool whole_text, simple_dir;
    double height;
    int pad_top, pad_bottom, pad_x;
    double x0, x1, y0, y1;
};

struct glyph_id {
    int glyph, face;
};

struct glyph_key {
    uint32_t kind;
    int32_t glyph, deco, pad;
    struct ba_sized *sized;
};

struct shape_key {
    const struct ba_sized *sized;
    hb_language_t lang;
    uint32_t script;
    int32_t rtl, features, pre, n, post;
};

struct stroke_key {
    uint32_t shape;
    int32_t ox, oy, bx, by, tol;
};

static double pos_x(const ASS_Renderer *r, double x)
{
    return x * r->content_w / r->par / r->track->PlayResX + r->set.left;
}

static double pos_y(const ASS_Renderer *r, double y)
{
    return y * r->content_h / r->track->PlayResY + r->set.top;
}

static bool in_video(const struct ba_eval *s)
{
    return s->explicit || !s->r->set.use_margins;
}

static double margin_x(const struct ba_eval *s, double x, bool right)
{
    const ASS_Renderer *r = s->r;
    if (in_video(s))
        return pos_x(r, x);
    return x * r->fit_w / r->par / r->track->PlayResX + (right ? r->width - r->fit_w : 0);
}

static double margin_y(const struct ba_eval *s, double y, double share)
{
    const ASS_Renderer *r = s->r;
    if (in_video(s))
        return pos_y(r, y);
    return y * r->fit_h / r->track->PlayResY + (r->height - r->fit_h) * share;
}

static struct sizing size_look(struct layout *t, int look)
{
    const struct ba_look *l = &t->desk->looks.v[look];
    const struct ba_eval *s = t->s;
    double size = fabs(l->font_size * s->screen_y);
    struct sizing z = {look, size, l->scale_x, l->scale_y, 1,
                       ba_d6(l->hspacing * s->screen_x / t->r->par * l->scale_x)};
    double want = t->r->set.hinting == ASS_HINTING_NONE ? 256 : l->scale_y * size;
    if (want && size) {
        z.fix = want / size;
        z.sx /= z.fix;
        z.sy /= z.fix;
        z.size = want;
    }
    return z;
}

static bool ignorable(uint32_t c)
{
    return c == 0xad || c == 0x34f || c == 0x61c || (c >= 0x17b4 && c <= 0x17b5) ||
           (c >= 0x180b && c <= 0x180e) || (c >= 0x200b && c <= 0x200f) ||
           (c >= 0x202a && c <= 0x202e) || (c >= 0x2060 && c <= 0x206f) ||
           (c >= 0xfe00 && c <= 0xfe0f) || c == 0xfeff || (c >= 0xfff0 && c <= 0xfff8) ||
           (c >= 0x1d173 && c <= 0x1d17a) || (c >= 0xe0000 && c <= 0xe0fff);
}

static int cell_deco(const struct layout *t, const struct ba_cell *c)
{
    const struct ba_look *l = &t->desk->looks.v[c->look];
    return l->deco | (l->font->vertical && c->cp >= BA_VERTICAL_FROM ? DECO_ROTATE : 0);
}

static bool weak_script(hb_script_t s)
{
    return s == HB_SCRIPT_COMMON || s == HB_SCRIPT_INHERITED;
}

static void find_scripts(struct layout *t)
{
    hb_unicode_funcs_t *funcs = hb_unicode_funcs_get_default();
    hb_script_t last = HB_SCRIPT_UNKNOWN;
    bool back = false;
    for (int i = 0; i < t->n; i++) {
        struct ba_cell *c = &t->cells[i];
        c->script = c->cp < 0x80 && ((c->cp | 32) < 'a' || (c->cp | 32) > 'z') ?
                    HB_SCRIPT_COMMON : hb_unicode_script(funcs, c->cp);
        if (!weak_script(c->script))
            last = c->script;
        else if (last != HB_SCRIPT_UNKNOWN)
            c->script = last;
        else
            back = true;
    }
    last = HB_SCRIPT_UNKNOWN;
    for (int i = t->n - 1; back && i >= 0; i--) {
        struct ba_cell *c = &t->cells[i];
        if (!weak_script(c->script))
            last = c->script;
        else if (last != HB_SCRIPT_UNKNOWN)
            c->script = last;
    }
}

static void find_glyph(ASS_Renderer *r, struct ba_font *font, struct ba_cell *c)
{
    struct {
        struct ba_font *font;
        uint64_t cp;
    } key = {font, c->cp};
    bool fresh;
    struct glyph_id *id = ba_map_get(&r->glyph_ids, &key, sizeof(key), r->frame, &fresh);
    if (!id)
        return;
    if (fresh) {
        ba_fonts_lock(r->fonts);
        id->glyph = ba_font_glyph(r->fonts, font, c->cp, &id->face);
        ba_fonts_unlock(r->fonts);
        ba_map_publish(&r->glyph_ids, id);
    }
    c->glyph = id->glyph;
    c->face = id->face;
}

static void find_runs(struct layout *t)
{
    find_scripts(t);
    int run = 0;
    for (int i = 0; i < t->n; i++) {
        struct ba_cell *c = &t->cells[i];
        const struct ba_look *l = &t->desk->looks.v[c->look];
        c->skip = ignorable(c->cp);
        if (c->drawing < 0 && !c->skip)
            find_glyph(t->r, l->font, c);
        if (i) {
            struct ba_cell *p = c - 1;
            if (l->font != t->desk->looks.v[p->look].font || (!c->skip && c->face != p->face) ||
                c->script != p->script || c->run_start || (!t->whole_text && l->hspacing) ||
                cell_deco(t, c) != cell_deco(t, p))
                run++;
            else if (c->skip)
                c->face = p->face;
        }
        c->run = run;
    }
}

static bool bidi_break(const struct layout *t, int i)
{
    return i == t->n - 1 || t->desk->bidi.v[i] == FRIBIDI_TYPE_BS ||
           (!t->whole_text && (t->cells[i + 1].run_start ||
                               t->desk->looks.v[t->cells[i].look].hspacing));
}

static bool never_rtl(uint32_t cp)
{
    return cp < 0x590 || (cp >= 0x2e80 && cp < 0xd800) || cp == 0xfffc;
}

static bool find_levels(struct layout *t)
{
    ASS_Renderer *r = t->r;
    struct ba_desk *desk = t->desk;
    if (!ba_vec_reserve(&desk->text, t->n, sizeof(*desk->text.v)) ||
        !ba_vec_reserve(&desk->levels, t->n, sizeof(*desk->levels.v)) ||
        !ba_vec_reserve(&desk->bidi, t->n, sizeof(*desk->bidi.v)) ||
        !ba_vec_reserve(&desk->order, t->n, sizeof(*desk->order.v)))
        return false;
    t->simple_dir = true;
    for (int i = 0; i < t->n; i++) {
        desk->text.v[i] = t->cells[i].cp;
        desk->levels.v[i] = 0;
        t->simple_dir &= never_rtl(t->cells[i].cp);
    }
    if (t->simple_dir)
        return true;

    _Static_assert(sizeof(FriBidiCharType) == 4 && sizeof(FriBidiLevel) == 1, "");
    FriBidiCharType *types = (FriBidiCharType *) desk->bidi.v;
    fribidi_get_bidi_types(desk->text.v, t->n, types);
    bool brackets = r->track->parser_priv->features & 1u << ASS_FEATURE_BIDI_BRACKETS;
    FriBidiBracketType *pairs = brackets ? calloc(t->n, sizeof(*pairs)) : NULL;
    if (pairs)
        fribidi_get_bracket_types(desk->text.v, t->n, types, pairs);
    bool ok = true;
    for (int i = 0, from = 0; i < t->n && ok; i++) {
        if (!bidi_break(t, i))
            continue;
        FriBidiParType dir = t->s->encoding == -1 ? FRIBIDI_PAR_ON : FRIBIDI_PAR_LTR;
        ok = fribidi_get_par_embedding_levels_ex(types + from, pairs ? pairs + from : NULL,
                                                 i - from + 1, &dir, desk->levels.v + from);
        from = i + 1;
    }
    free(pairs);
    return ok;
}

static hb_language_t script_language(hb_script_t script)
{
    static const struct { hb_script_t script; const char *lang; } table[] = {
        {HB_SCRIPT_LATIN, "en"}, {HB_SCRIPT_HIRAGANA, "ja"}, {HB_SCRIPT_KATAKANA, "ja"},
        {HB_SCRIPT_CYRILLIC, "ru"}, {HB_SCRIPT_ARABIC, "ar"}, {HB_SCRIPT_HEBREW, "he"},
        {HB_SCRIPT_GREEK, "el"}, {HB_SCRIPT_HANGUL, "ko"}, {HB_SCRIPT_THAI, "th"},
        {HB_SCRIPT_DEVANAGARI, "hi"}, {HB_SCRIPT_ARMENIAN, "hy"}, {HB_SCRIPT_BENGALI, "bn"},
        {HB_SCRIPT_CANADIAN_ABORIGINAL, "iu"}, {HB_SCRIPT_CHEROKEE, "chr"},
        {HB_SCRIPT_COPTIC, "cop"}, {HB_SCRIPT_GEORGIAN, "ka"}, {HB_SCRIPT_GUJARATI, "gu"},
        {HB_SCRIPT_GURMUKHI, "pa"}, {HB_SCRIPT_KANNADA, "kn"}, {HB_SCRIPT_LAO, "lo"},
        {HB_SCRIPT_MALAYALAM, "ml"}, {HB_SCRIPT_MONGOLIAN, "mn"}, {HB_SCRIPT_ORIYA, "or"},
        {HB_SCRIPT_SYRIAC, "syr"}, {HB_SCRIPT_TAMIL, "ta"}, {HB_SCRIPT_TELUGU, "te"},
        {HB_SCRIPT_TIBETAN, "bo"}, {HB_SCRIPT_ETHIOPIC, "am"}, {HB_SCRIPT_KHMER, "km"},
        {HB_SCRIPT_MYANMAR, "my"}, {HB_SCRIPT_SINHALA, "si"}, {HB_SCRIPT_THAANA, "dv"},
        {HB_SCRIPT_BUHID, "bku"}, {HB_SCRIPT_HANUNOO, "hnn"}, {HB_SCRIPT_TAGALOG, "tl"},
        {HB_SCRIPT_TAGBANWA, "tbw"}, {HB_SCRIPT_UGARITIC, "uga"}, {HB_SCRIPT_BUGINESE, "bug"},
        {HB_SCRIPT_OLD_PERSIAN, "peo"}, {HB_SCRIPT_SYLOTI_NAGRI, "syl"}, {HB_SCRIPT_NKO, "nko"},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (table[i].script == script)
            return hb_language_from_string(table[i].lang, -1);
    }
    return hb_language_get_default();
}

enum { FEAT_VERT = 1, FEAT_LIGA = 2, FEAT_KERN = 4 };

static void shape_run(struct ba_desk *desk, struct shaped *out, const struct shape_key *k,
                      const uint32_t *text)
{
    unsigned vert = !!(k->features & FEAT_VERT), liga = !!(k->features & FEAT_LIGA);
    unsigned kern = !!(k->features & FEAT_KERN);
    hb_feature_t features[] = {
        {HB_TAG('v', 'e', 'r', 't'), vert, 0, UINT_MAX},
        {HB_TAG('v', 'k', 'n', 'a'), vert, 0, UINT_MAX},
        {HB_TAG('k', 'e', 'r', 'n'), kern, 0, UINT_MAX},
        {HB_TAG('l', 'i', 'g', 'a'), liga, 0, UINT_MAX},
        {HB_TAG('c', 'l', 'i', 'g'), liga, 0, UINT_MAX},
    };
    hb_segment_properties_t props = {
        .direction = k->rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR,
        .script = k->script,
        .language = k->lang,
    };
    hb_buffer_reset(desk->hb);
    hb_buffer_add_utf32(desk->hb, text, k->pre + k->n + k->post, k->pre, k->n);
    hb_buffer_set_segment_properties(desk->hb, &props);
    hb_shape(k->sized->hb, desk->hb, features, 5);

    unsigned n;
    const hb_glyph_info_t *info = hb_buffer_get_glyph_infos(desk->hb, &n);
    const hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(desk->hb, NULL);
    out->v = ba_crumb_get(n * sizeof(*out->v));
    out->n = out->v ? n : 0;
    for (int i = 0; i < out->n; i++) {
        out->v[i] = (struct shaped_glyph) {
            info[i].codepoint, info[i].cluster - k->pre,
            pos[i].x_offset, pos[i].y_offset, pos[i].x_advance, pos[i].y_advance,
        };
    }
}

static bool joiner(uint32_t c)
{
    return c == 0x200c || c == 0x200d;
}

static const struct shaped *shaped_run(struct layout *t, int from, int to,
                                       const struct sizing *z)
{
    ASS_Renderer *r = t->r;
    struct ba_desk *desk = t->desk;
    const struct ba_cell *c = &t->cells[from];
    const struct ba_look *l = &desk->looks.v[c->look];
    int pre = 0, post = 0;
    if (t->whole_text) {
        pre = from < 5 ? from : 5;
        post = t->n - to < 5 ? t->n - to : 5;
    } else {
        pre = from && !c->run_start && joiner(c[-1].cp);
        post = to < t->n && !t->cells[to].run_start && joiner(t->cells[to].cp);
    }
    const char *lang = r->track->Language;
    struct shape_key key = {
        .sized = ba_face_sized(r->fonts, l->font->faces[c->face], z->size),
        .lang = lang ? hb_language_from_string(lang, -1) : script_language(c->script),
        .script = c->script,
        .rtl = desk->levels.v[from] & 1,
        .features = (l->font->vertical ? FEAT_VERT : 0) |
                    (!l->hspacing && r->set.shaper ? FEAT_LIGA : 0) |
                    (r->track->Kerning && r->set.shaper ? FEAT_KERN : 0),
        .pre = pre, .n = to - from, .post = post,
    };
    if (!key.sized)
        return NULL;
    size_t bytes = (pre + key.n + post) * sizeof(uint32_t);
    desk->key.n = 0;
    if (!ba_vec_reserve(&desk->key, sizeof(key) + bytes, 1))
        return NULL;
    const uint32_t *text = desk->text.v + from - pre;
    memcpy(desk->key.v, &key, sizeof(key));
    memcpy(desk->key.v + sizeof(key), text, bytes);
    bool fresh;
    struct shaped *out = ba_map_get(&r->shaped, desk->key.v, sizeof(key) + bytes, r->frame, &fresh);
    if (fresh) {
        pthread_mutex_lock(&key.sized->face->lock);
        shape_run(desk, out, &key, text);
        pthread_mutex_unlock(&key.sized->face->lock);
        ba_map_publish(&r->shaped, out);
    }
    return out;
}

static bool shape_cells(struct layout *t)
{
    ASS_Renderer *r = t->r;
    struct ba_desk *desk = t->desk;
    struct sizing z = {.look = -1};
    for (int i = 0; i < t->n; i++)
        t->cells[i].skip = t->cells[i].drawing < 0;
    for (int from = 0, to; from < t->n; from = to) {
        struct ba_cell *c = &t->cells[from];
        to = from + 1;
        if (c->drawing >= 0)
            continue;
        while (to < t->n && t->cells[to].run == c->run &&
               desk->levels.v[to] == desk->levels.v[from])
            to++;
        if (z.look != c->look)
            z = size_look(t, c->look);
        const struct shaped *run = z.size > 0 ? shaped_run(t, from, to, &z) : NULL;
        if (!run)
            continue;
        for (int i = 0; i < run->n; i++) {
            const struct shaped_glyph *g = &run->v[i];
            struct ba_cell *root = c + g->cluster;
            struct ba_glyph *out = ba_push(&desk->glyphs);
            if (!out)
                return false;
            if (!root->n)
                root->first = desk->glyphs.n - 1;
            root->n++;
            root->skip = false;
            *out = (struct ba_glyph) {
                .ox = ba_lrint(g->ox * z.sx), .oy = ba_lrint(-g->oy * z.sy),
                .ax = ba_lrint(g->ax * z.sx), .ay = ba_lrint(-g->ay * z.sy),
            };
            struct glyph_key key = {1, g->id, cell_deco(t, root), 0,
                ba_face_sized(r->fonts, desk->looks.v[c->look].font->faces[c->face], z.size)};
            bool fresh;
            out->shape = ba_map_get(&r->shapes, &key, sizeof(key), r->frame, &fresh);
            if (fresh) {
                struct ba_shape *s = out->shape;
                s->id = ba_new_id(r);
                pthread_mutex_lock(&key.sized->face->lock);
                s->valid = ba_glyph_outline(key.sized, g->id, r->set.hinting, key.deco,
                                            &s->o, &s->advance);
                pthread_mutex_unlock(&key.sized->face->lock);
                s->box = ba_outline_cbox(&s->o);
                s->way = s->valid ? ba_outline_way(&s->o) : 0;
                ba_map_publish(&r->shapes, s);
            }
            root->adv_x += out->ax;
            root->adv_y += out->ay;
        }
    }
    return true;
}

struct ba_shape *ba_drawing_shape(struct ba_desk *desk, const char *text, int len)
{
    ASS_Renderer *r = desk->r;
    desk->key.n = 0;
    // a long text is not copied: 128 bits tell it from others as well
    struct {
        uint32_t kind, len;
        uint64_t hash[2];
    } brief = {3, len, {0}};
    bool fresh;
    struct ba_shape *s;
    if (len >= LONG_TEXT) {
        brief.hash[0] = ba_hash(text, len);
        brief.hash[1] = ba_hash_other(text, len);
        s = ba_map_get(&r->shapes, &brief, sizeof(brief), r->frame, &fresh);
    } else {
        if (!ba_vec_reserve(&desk->key, len + 4, 1))
            return NULL;
        uint32_t kind = 2;
        memcpy(desk->key.v, &kind, 4);
        memcpy(desk->key.v + 4, text, len);
        s = ba_map_get(&r->shapes, desk->key.v, len + 4, r->frame, &fresh);
    }
    if (!fresh)
        return s;
    if (len >= LONG_TEXT)
        ba_map_brief(s);
    struct ba_rect box;
    s->id = ba_new_id(r);
    s->valid = ba_outline_from_drawing(&s->o, &box, text, len);
    s->advance = box.x1 - box.x0;
    s->asc = box.y1 - box.y0;
    s->box = ba_outline_cbox(&s->o);
    ba_map_publish(&r->shapes, s);
    return s;
}

#define CLIP_DETAIL 0.125  // of a pixel: how far the edge of a clip may be off

static double drawing_unit(int scale)
{
    int shift = (scale - 1) & 31;
    return shift == 31 ? 0 : 1.0 / (1 << shift);
}

static bool measure_drawing(struct layout *t, struct ba_cell *c)
{
    ASS_Renderer *r = t->r;
    struct ba_desk *desk = t->desk;
    const struct ba_drawing *d = &desk->drawings.v[c->drawing];
    const struct ba_look *l = &desk->looks.v[c->look];
    struct ba_shape *s = ba_drawing_shape(desk, d->text, d->len);
    struct ba_glyph *g = s ? ba_push(&desk->glyphs) : NULL;
    if (!g)
        return false;
    double w = drawing_unit(d->scale);
    c->sx = l->scale_x * w * t->s->screen_x / r->par;
    c->sy = l->scale_y * w * t->s->screen_y;
    int32_t desc = 64 * d->pbo, asc = s->asc - desc;
    c->dy = -asc * c->sy;
    c->asc = ba_lrint(asc * c->sy);
    c->desc = ba_lrint(desc * c->sy);
    c->x0 = ba_lrint(s->box.x0 * c->sx);
    c->x1 = ba_lrint(s->box.x1 * c->sx);
    c->adv_x = ba_lrint(s->advance * c->sx);
    c->first = desk->glyphs.n - 1;
    c->n = 1;
    *g = (struct ba_glyph) {.shape = s, .ax = c->adv_x};
    return true;
}

static bool measure_cells(struct layout *t)
{
    ASS_Renderer *r = t->r;
    struct ba_desk *desk = t->desk;
    struct sizing z = {.look = -1};
    for (int i = 0; i < t->n; i++) {
        struct ba_cell *c = &t->cells[i];
        const struct ba_look *l = &desk->looks.v[c->look];
        if (c->drawing >= 0) {
            if (!measure_drawing(t, c))
                return false;
        } else {
            if (z.look != c->look)
                z = size_look(t, c->look);
            c->sx = z.sx;
            c->sy = z.sy;
            c->hsp = z.hsp;
            struct ba_face *face = l->font->faces[c->face];
            struct ba_sized *sized = z.size > 0 ? ba_face_sized(r->fonts, face, z.size) : NULL;
            if (sized) {
                c->asc = ba_lrint(FT_MulFix(face->ft->ascender, sized->ft.y_scale) * z.sy);
                c->desc = ba_lrint(FT_MulFix(-face->ft->descender, sized->ft.y_scale) * z.sy);
            }
            if (c->n) {
                const struct ba_shape *s = desk->glyphs.v[c->first].shape;
                c->x0 = ba_lrint(s->box.x0 * z.sx);
                c->x1 = ba_lrint(s->box.x1 * z.sx);
            }
        }
        if (i && !l->italic && desk->looks.v[c[-1].look].italic) {
            struct ba_cell *p = c - 1;
            while (p > t->cells && p->x0 == p->x1 && desk->looks.v[p->look].italic)
                p--;
            if (p->x1 > p->adv_x)
                p->adv_x = p->x1;
        }
        c->adv_x += c->hsp;
    }
    int32_t x = 0, y = 0;
    for (int i = 0; i < t->n; i++) {
        t->cells[i].x = x;
        t->cells[i].y = y;
        x += t->cells[i].adv_x;
        y += t->cells[i].adv_y;
    }
    return true;
}

static bool can_break(const struct layout *t, int i)
{
#ifdef BA_UNIBREAK
    if (t->desk->breaks.n)
        return t->desk->breaks.v[i] == LINEBREAK_ALLOWBREAK;
#endif
    return t->cells[i].cp == ' ';
}

static bool must_break(const struct layout *t, int i)
{
#ifdef BA_UNIBREAK
    if (t->desk->breaks.n)
        return t->desk->breaks.v[i] == LINEBREAK_MUSTBREAK;
#endif
    return t->cells[i].cp == '\n';
}

static int32_t span_width(const struct layout *t, int from, int to)
{
    return t->cells[to].x1 + t->cells[to].x - t->cells[from].x0 - t->cells[from].x;
}

static void wrap(struct layout *t, double width)
{
    struct ba_desk *desk = t->desk;
    desk->breaks.n = 0;
#ifdef BA_UNIBREAK
    ASS_Renderer *r = t->r;
    if ((r->track->parser_priv->features & 1u << ASS_FEATURE_WRAP_UNICODE) &&
        ba_vec_reserve(&desk->breaks, t->n, 1)) {
        set_linebreaks_utf32(desk->text.v, t->n, r->track->Language, desk->breaks.v);
        desk->breaks.n = t->n;
    }
#endif
    int start = 0, last = -1;
    for (int i = 0; i < t->n; i++) {
        int at = -1, kind = 0;
        if (must_break(t, i)) {
            kind = 2;
            at = i;
        } else if (span_width(t, start, i) >= width * 64 && t->cells[i].cp != ' ' &&
                   t->s->wrap != 2) {
            kind = 1;
            at = last;
        }
        if (can_break(t, i))
            last = i;
        if (at >= 0 && at + 1 < t->n) {
            start = at + 1;
            t->cells[start].brk = kind;
            last = -1;
        }
    }
}

static int last_visible(const struct layout *t, int from, int end)
{
    int i = end - 1;
    while (i > from && t->cells[i].cp == ' ')
        i--;
    return i;
}

static bool balance_pass(struct layout *t)
{
    bool moved = false;
    int s1 = -1, s2 = -1, s3 = 0;
    for (int i = 0; i <= t->n; i++) {
        if (i < t->n && !t->cells[i].brk)
            continue;
        s1 = s2;
        s2 = s3;
        s3 = i;
        if (s1 < 0 || t->cells[s2].brk != 1)
            continue;
        int old_end = last_visible(t, s1, s2), w = old_end;
        while (w > s1 && !can_break(t, w))
            w--;
        int end = w;
        while (end > s1 && t->cells[end].cp == ' ')
            end--;
        if (t->cells[w].cp == ' ')
            w++;
        if (w == s1)
            continue;
        int tail = last_visible(t, s2, s3);
        int before = abs(span_width(t, s1, old_end) - span_width(t, s2, tail));
        int after = abs(span_width(t, s1, end) - span_width(t, w, tail));
        if (after < before) {
            t->cells[w].brk = 1;
            t->cells[s2].brk = 0;
            s2 = w;
            moved = true;
        }
    }
    return moved;
}

static bool blank(const struct ba_cell *c)
{
    return (c->cp == ' ' || c->cp == '\n') && !c->brk;
}

static void trim_cell(struct ba_cell *c)
{
    c->skip = c->trimmed = true;
}

static void trim(struct layout *t)
{
    struct ba_cell *c = t->cells;
    int n = t->n;
    for (int i = n - 1; i && blank(&c[i]); i--)
        trim_cell(&c[i]);
    int lead = 0;
    while (lead < n && blank(&c[lead]))
        trim_cell(&c[lead++]);
    if (lead < n)
        c[lead].run_start = true;
    for (int i = 0; i < n; i++) {
        if (!c[i].brk)
            continue;
        for (int j = i - 1; j > 0 && blank(&c[j]); j--)
            trim_cell(&c[j]);
        int at = i;
        if (c[i].cp == ' ' || c[i].cp == '\n') {
            trim_cell(&c[i]);
            for (at = i + 1; at < n && blank(&c[at]); at++)
                trim_cell(&c[at]);
            i = at - 1;
        }
        if (at < n)
            c[at].run_start = true;
    }
}

static bool end_line(struct layout *t, double scale, int asc, int desc,
                     double border_x, double border_y)
{
    struct ba_dline *line = ba_push(&t->desk->lines);
    if (!line)
        return false;
    line->asc = scale * asc;
    line->desc = scale * desc;
    t->height += line->asc + line->desc;
    t->pad_bottom = t->s->border_y * border_y + 0.5;
    if (t->desk->lines.n == 1)
        t->pad_top = t->pad_bottom;
    int pad = t->s->border_x * border_x + 0.5;
    t->pad_x = pad > t->pad_x ? pad : t->pad_x;
    return true;
}

static bool measure_lines(struct layout *t)
{
    double scale = 0.5 / 64, border_x = 0, border_y = 0;
    int asc = 0, desc = 0;
    bool empty = true;
    t->desk->lines.n = 0;
    for (int i = 0; i < t->n; i++) {
        const struct ba_cell *c = &t->cells[i];
        const struct ba_look *l = &t->desk->looks.v[c->look];
        if (c->brk) {
            if (!end_line(t, scale, asc, desc, border_x, border_y))
                return false;
            empty = true;
            asc = desc = 0;
            border_x = border_y = 0;
            scale = 0.5 / 64;
        }
        if (empty && !c->trimmed) {
            empty = false;
            asc = desc = 0;
            border_x = border_y = 0;
        } else if (!empty && c->trimmed) {
            continue;
        }
        asc = c->asc > asc ? c->asc : asc;
        desc = c->desc > desc ? c->desc : desc;
        border_x = greater(border_x, l->border_x);
        border_y = greater(border_y, l->border_y);
        if (c->cp != '\n')
            scale = 1.0 / 64;
    }
    if (!end_line(t, scale, asc, desc, border_x, border_y))
        return false;
    t->height += (t->desk->lines.n - 1) * t->r->set.line_spacing;
    return true;
}

static int32_t fill_edge(struct layout *t, int from, int to, double done)
{
    struct ba_cell *a = &t->cells[from], *b = &t->cells[to - 1];
    while (a < b && a->skip)
        a++;
    while (a < b && b->skip)
        b--;
    int32_t x0 = a->x, x1 = b->x + (b->n ? t->desk->glyphs.v[b->first].ax : 0);
    double angle = fmod(t->desk->looks.v[t->cells[from].look].frz, 360);
    if (angle > 90 && angle < 270) {
        done = 1 - done;
        for (int i = from; i < to; i++)
            t->cells[i].reset = true;
    }
    return x0 + ba_lrint((x1 - x0) * done);
}

static void karaoke(struct layout *t)
{
    long long now = t->s->now - t->s->event->Start;
    int32_t timing = 0, skip = 0;
    int effect = FX_NONE, start = -1;
    bool was_reset = false;
    for (int i = 0; i <= t->n; i++) {
        if (i < t->n && !t->cells[i].run_start) {
            if (t->cells[i].reset) {
                was_reset = true;
                skip = 0;
            }
            skip += (uint32_t) t->cells[i].skip_timing;
            continue;
        }
        int from = start;
        start = i;
        if (from < 0)
            continue;
        struct ba_cell *c = &t->cells[from];
        if (c->effect)
            effect = c->effect;
        if (!effect)
            continue;
        if (c->reset)
            timing = 0;
        long long t0 = (long long) timing + c->skip_timing, t1 = t0 + c->timing;
        timing = (was_reset ? 0 : t1) + skip;
        skip = 0;
        was_reset = false;
        for (int k = from; k < i; k++)
            t->cells[k].reset = false;
        if (effect != FX_KF)
            t1 = t0;
        if (now < t0)
            ba_steady(t->s, t0);
        else if (now < t1)
            ba_unsteady(t->s);
        int32_t x = now < t0 ? -100000000 : now >= t1 ? 100000000 :
                    fill_edge(t, from, i, (double) (now - t0) / (t1 - t0));
        for (int k = from; k < i; k++) {
            t->cells[k].effect = effect;
            t->cells[k].timing = x - t->cells[k].x;
        }
    }
}

static bool reorder(struct layout *t)
{
    ASS_Renderer *r = t->r;
    struct ba_desk *desk = t->desk;
    int *map = desk->order.v;
    for (int i = 0; i < t->n; i++)
        map[i] = i;
    FriBidiParType base = t->s->encoding == -1 ? FRIBIDI_PAR_ON : FRIBIDI_PAR_LTR;
    for (int i = 0, from = 0; !t->simple_dir && i < t->n; i++) {
        if (!bidi_break(t, i) && !t->cells[i + 1].brk)
            continue;
        if (!fribidi_reorder_line(0, (FriBidiCharType *) desk->bidi.v, i - from + 1, from, base,
                                  desk->levels.v, NULL, map))
            return false;
        from = i + 1;
    }

    int32_t x = 0, y = 0;
    int line = 1;
    for (int i = 0; i < t->n; i++) {
        struct ba_cell *c = &t->cells[map[i]];
        if (t->cells[i].brk) {
            x = 0;
            y += ba_d6(desk->lines.v[line - 1].desc);
            y += ba_d6(desk->lines.v[line].asc);
            y += ba_d6(r->set.line_spacing);
            line++;
        }
        if (c->skip)
            continue;
        int32_t gx = x, gy = y;
        for (int k = 0; k < c->n; k++) {
            struct ba_glyph *g = &desk->glyphs.v[c->first + k];
            g->x = g->ox + gx;
            g->y = g->oy + gy;
            gx += g->ax;
            gy += g->ay;
        }
        c->x = c->n ? desk->glyphs.v[c->first].x : x;
        x += c->adv_x;
        y += c->adv_y;
    }
    return true;
}

static bool printable(const struct ba_cell *c)
{
    return !c->skip && c->cp != '\n' && c->cp;
}

static void align(struct layout *t, double room)
{
    int side = t->s->alignment & 3, justify = t->s->justify;
    if (t->s->evt & EVT_HSCROLL) {
        justify = side;
        side = HALIGN_LEFT;
    }
    double widest = 0, width = 0;
    for (int i = 0; i <= t->n; i++) {
        if (i == t->n || t->cells[i].brk) {
            widest = greater(widest, width);
            width = 0;
        }
        if (i < t->n && printable(&t->cells[i]))
            width += t->cells[i].adv_x / 64.0;
    }
    double block = side == HALIGN_RIGHT ? room - widest :
                   side == HALIGN_CENTER ? (room - widest) / 2 : 0;
    double share = justify == ASS_JUSTIFY_LEFT ? 0 : justify == ASS_JUSTIFY_CENTER ? 0.5 :
                   justify == ASS_JUSTIFY_RIGHT ? 1 :
                   side == HALIGN_RIGHT ? 1 : side == HALIGN_CENTER ? 0.5 : 0;
    for (int from = 0, to; from < t->n; from = to) {
        width = 0;
        for (to = from; to < t->n && (to == from || !t->cells[to].brk); to++) {
            if (printable(&t->cells[to]))
                width += t->cells[to].adv_x / 64.0;
        }
        int32_t shift = ba_d6(block + (widest - width) * share);
        for (int i = from; i < to; i++) {
            struct ba_cell *c = &t->cells[i];
            c->x += shift;
            for (int k = 0; k < c->n; k++)
                t->desk->glyphs.v[c->first + k].x += shift;
        }
    }
}

static void find_box(struct layout *t)
{
    t->x0 = 32000;
    t->x1 = -32000;
    t->y0 = -t->desk->lines.v[0].asc;
    t->y1 = t->y0 + t->height;
    for (int i = 0; i < t->n; i++) {
        const struct ba_cell *c = &t->cells[i];
        if (c->skip)
            continue;
        t->x0 = lesser(t->x0, c->x / 64.0);
        t->x1 = greater(t->x1, (c->x + c->adv_x) / 64.0);
    }
}

static void shear(struct layout *t)
{
    int32_t up = 0;
    for (int i = 0; i < t->n; i++) {
        struct ba_cell *c = &t->cells[t->desk->order.v[i]];
        const struct ba_look *l = &t->desk->looks.v[c->look];
        if (t->cells[i].brk || (!t->whole_text && t->cells[i].run_start))
            up = 0;
        if (!l->scale_x || !l->scale_y)
            c->skip = true;
        if (c->skip || !l->fay)
            continue;
        double fay = l->fay / c->sx * c->sy;
        for (int k = 0; k < c->n; k++) {
            struct ba_glyph *g = &t->desk->glyphs.v[c->first + k];
            g->y += up + fay * g->ox;
            up += fay * g->ax;
        }
    }
}

static void base_point(const struct layout *t, double *x, double *y)
{
    int side = t->s->alignment & 3, vert = t->s->alignment & 12;
    *x = side == HALIGN_LEFT ? t->x0 : side == HALIGN_CENTER ? (t->x0 + t->x1) / 2 :
         side == HALIGN_RIGHT ? t->x1 : 0;
    *y = vert == VALIGN_TOP ? t->y0 : vert == VALIGN_CENTER ? (t->y0 + t->y1) / 2 :
         vert == VALIGN_SUB ? t->y1 : 0;
}

static double pick_margin(int event, int style)
{
    return event ? event : style;
}

static struct ba_dvec place(const struct layout *t, double left)
{
    const struct ba_eval *s = t->s;
    const ASS_Renderer *r = t->r;
    struct ba_desk *desk = t->desk;
    struct ba_dvec d = {0, 0};
    double asc = desk->lines.v[0].asc;
    bool fixed = s->evt & EVT_POSITIONED;
    if (fixed) {
        double bx, by;
        base_point(t, &bx, &by);
        d.x = pos_x(r, s->pos_x) - bx;
        d.y = pos_y(r, s->pos_y) - by;
    }
    if (s->evt & EVT_HSCROLL)
        d.x = s->scroll == SCROLL_RL ? pos_x(r, r->track->PlayResX - s->scroll_shift) :
              pos_x(r, s->scroll_shift) - (t->x1 - t->x0);
    else if (!fixed)
        d.x = left;

    if (s->evt & EVT_VSCROLL) {
        d.y = s->scroll == SCROLL_TB ?
              margin_y(s, s->scroll_y0 + s->scroll_shift, 0.5) - t->y1 :
              margin_y(s, s->scroll_y1 - s->scroll_shift, 0.5) - t->y0;
        return d;
    }
    if (fixed)
        return d;
    double margin = pick_margin(s->event->MarginV, s->style->MarginV);
    switch (s->alignment & 12) {
    case VALIGN_TOP:
        d.y = margin_y(s, margin, 0) + asc;
        break;
    case VALIGN_CENTER:
        d.y = margin_y(s, r->track->PlayResY / 2.0, 0.5) - (t->y0 + t->y1) / 2;
        break;
    default: {
        double line = s->explicit ? 0 : r->set.line_position;
        double bottom = margin_y(s, r->track->PlayResY - margin, 1);
        double top = margin_y(s, 0, 0);
        d.y = bottom + (top - bottom) * line / 100 - t->height + asc;
        if (line > 0 && d.y < top + asc)
            d.y = top + asc;
    }
    }
    return d;
}

static int clamp_int(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static void place_clip(const struct layout *t, struct ba_sprite *sp)
{
    const struct ba_eval *s = t->s;
    const ASS_Renderer *r = t->r;
    struct ba_rect c = {0, 0, r->set.frame_w, r->set.frame_h};
    if (in_video(s)) {
        double kx = (double) r->content_w / r->track->PlayResX;
        c.x0 = lround(s->clip[0] * kx + r->set.left);
        c.x1 = lround(s->clip[2] * kx + r->set.left);
        c.y0 = lround(pos_y(r, s->clip[1]));
        c.y1 = lround(pos_y(r, s->clip[3]));
        if (s->explicit) {
            c.x0 = c.x0 > r->set.left ? c.x0 : r->set.left;
            c.y0 = c.y0 > r->set.top ? c.y0 : r->set.top;
            c.x1 = lesser(c.x1, r->set.left + r->content_w);
            c.y1 = lesser(c.y1, r->set.top + r->content_h);
        }
    }
    if (s->evt & EVT_VSCROLL) {
        int y0 = lround(pos_y(r, s->scroll_y0)), y1 = lround(pos_y(r, s->scroll_y1));
        c.y0 = c.y0 > y0 ? c.y0 : y0;
        c.y1 = c.y1 < y1 ? c.y1 : y1;
    }
    if (!s->clip_inverse) {
        c.x0 = clamp_int(c.x0, 0, r->width);
        c.y0 = clamp_int(c.y0, 0, r->height);
        c.x1 = clamp_int(c.x1, 0, r->width);
        c.y1 = clamp_int(c.y1, 0, r->height);
    }
    sp->clip = c;
    sp->clip_inverse = s->clip_inverse;
}

struct xform {
    double m[3][3];
};

static void look_matrix(const struct layout *t, const struct ba_look *l,
                        const struct ba_cell *c, struct ba_dvec shift, struct ba_dvec pos,
                        double m[3][3])
{
    double par = t->r->par;
    double rx = l->frx * M_PI / 180, ry = l->fry * M_PI / 180, rz = l->frz * M_PI / 180;
    double sx = -sin(rx), cx = cos(rx), sy = sin(ry), cy = cos(ry), sz = -sin(rz), cz = cos(rz);
    double fax = l->fax * c->sx / c->sy, fay = l->fay * c->sy / c->sx;
    double a[3] = {1, fax, shift.x + c->asc * fax}, b[3] = {fay, 1, shift.y};
    double dist = 20000 * t->s->blur_y;
    double dx = pos.x - shift.x * par, dy = pos.y - shift.y;
    for (int i = 0; i < 3; i++) {
        double x2 = a[i] * cz - b[i] * sz, y2 = a[i] * sz + b[i] * cz;
        double y3 = y2 * cx, z3 = y2 * sx;
        double x4 = x2 * cy - z3 * sy, z4 = x2 * sy + z3 * cy;
        if (i == 2)
            z4 += dist;
        m[0][i] = (z4 * dx + x4 * dist * par) / 64;
        m[1][i] = (z4 * dy + y3 * dist) / 64;
        m[2][i] = z4;
    }
}

static bool center_matrix(double m[3][3], struct ba_rect box, struct ba_dvec *center)
{
    double x = ((double) box.x0 + box.x1) / 2, y = ((double) box.y0 + box.y1) / 2;
    double z = m[2][0] * x + m[2][1] * y + m[2][2];
    if (!(z > 0))
        return false;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            m[i][j] /= z;
    center->x = m[0][0] * x + m[0][1] * y + m[0][2];
    center->y = m[1][0] * x + m[1][1] * y + m[1][2];
    return fabs(center->x) < 1e6 && fabs(center->y) < 1e6;
}

static void scale_matrix(double out[3][3], double m[3][3], double sx, double sy,
                         double ox, double oy)
{
    for (int i = 0; i < 3; i++) {
        out[i][0] = m[i][0] * sx;
        out[i][1] = m[i][1] * sy;
        out[i][2] = m[i][0] * ox + m[i][1] * oy + m[i][2];
    }
}

static void slide(double m[3][3], double dx, double dy)
{
    for (int j = 0; j < 3; j++) {
        m[0][j] += m[2][j] * dx;
        m[1][j] += m[2][j] * dy;
    }
}

struct bounds {
    double x0, y0, x1, y1;
};

static void cover(struct bounds *b, double m[3][3], double x0, double y0, double x1, double y1)
{
    double xs[2] = {x0, x1}, ys[2] = {y0, y1};
    for (int i = 0; i < 4; i++) {
        double x = xs[i & 1], y = ys[i >> 1];
        double z = m[2][0] * x + m[2][1] * y + m[2][2];
        if (z < MIN_Z) {
            *b = (struct bounds) {-1e9, -1e9, 1e9, 1e9};
            return;
        }
        double px = (m[0][0] * x + m[0][1] * y + m[0][2]) / z;
        double py = (m[1][0] * x + m[1][1] * y + m[1][2]) / z;
        b->x0 = lesser(px, b->x0);
        b->y0 = lesser(py, b->y0);
        b->x1 = greater(px, b->x1);
        b->y1 = greater(py, b->y1);
    }
}

struct key {
    char *v;
    int n, cap;
};

static bool key_int(void *vec, int32_t v)
{
    struct key *key = vec;
    if (key->n + 4 > key->cap && !ba_vec_reserve(key, key->n + 4, 1))
        return false;
    memcpy(key->v + key->n, &v, 4);
    key->n += 4;
    return true;
}

typedef double fours __attribute__((vector_size(32)));
typedef int64_t long_fours __attribute__((vector_size(32)));

#define FOUR_PICK(test, a, b) (((test) & (long_fours) (a)) | (~(test) & (long_fours) (b)))

static void key_corners(void *key, double m[3][3], struct ba_rect box, int ox, int oy,
                        double steps)
{
    struct key *out = key;
    if (!ba_vec_reserve(out, out->n + 32, 1))
        return;
    fours x = {box.x0, box.x1, box.x0, box.x1}, y = {box.y0, box.y0, box.y1, box.y1};
    fours z = m[2][0] * x + m[2][1] * y + m[2][2], low = {MIN_Z, MIN_Z, MIN_Z, MIN_Z};
    fours k = 1 / (fours) FOUR_PICK(z > low, z, low);
    fours at[2] = {
        ((m[0][0] * x + m[0][1] * y + m[0][2]) * k - ox) * steps,
        ((m[1][0] * x + m[1][1] * y + m[1][2]) * k - oy) * steps,
    };
    int32_t v[8];
    for (int i = 0; i < 8; i++)
        v[i] = ba_lrint(lesser(greater(at[i & 1][i >> 1], -1e9), 1e9));
    memcpy(out->v + out->n, v, sizeof(v));
    out->n += sizeof(v);
}

static bool moving(const struct ba_eval *s)
{
    return s->r->fast &&
           (s->until <= s->now + 1 || s->event->Duration <= BRIEF_EVENT);
}

static double even_border(double v)
{
    return v > 0 ? ba_notch_value(ba_notch(v, BORDER_STEPS, 0.5), BORDER_STEPS) : 0;
}

static double finest_sigma(const struct ba_filter *f);

#define ROUND_STEPS 16.0
#define HALF_SEEN 0x80    // transparency from which a border may come from a map of distances
#define MOST_ROUND 80

// A glow is often made of dozens of borders to see through that grow or shrink. All of a
// letter's come from one map of distances, if they are round and stay so: how many pixels
// this one is wide, or 0 if it has to be drawn.
static double round_border(const struct layout *t, const struct ba_look *l, const struct ba_cell *c,
                           const struct ba_filter *f, const struct ba_shape *shape,
                           double m[3][3], double grow[2])
{
    ASS_Renderer *r = t->r;
    double px = t->s->border_x * l->border_x, py = t->s->border_y * l->border_y;
    if ((l->c[2] & 0xff) < HALF_SEEN || !(px > 0 && py > 0) || f->be > 1 || f->blur_x || f->blur_y ||
        (f->flags & (MASK_SHADOW | MASK_BOX)) || r->want_scene)
        return 0;
    double bx = 64 * px / c->sx / r->par, by = 64 * py / c->sy;
    double w = (double) shape->box.x1 - shape->box.x0, h = (double) shape->box.y1 - shape->box.y0;
    if (fabs(m[2][0]) * (w + bx) + fabs(m[2][1]) * (h + by) > 1e-4)
        return 0;
    double ux = m[0][0] * bx, uy = m[1][0] * bx, vx = m[0][1] * by, vy = m[1][1] * by;
    double u = sqrt(ux * ux + uy * uy), v = sqrt(vx * vx + vy * vy), wide = (u + v) / 2;
    if (!(wide > 0.25 && wide < MOST_ROUND) || fabs(u - v) > 0.01 * wide ||
        fabs(ux * vx + uy * vy) > 0.01 * wide * wide ||
        (fabs(m[0][0]) + fabs(m[1][0])) * w > 4 * MOST_ROUND ||
        (fabs(m[0][1]) + fabs(m[1][1])) * h > 4 * MOST_ROUND)
        return 0;
    grow[0] = bx;
    grow[1] = by;
    double steps = (l->c[2] & 0xff) < FAINT ? ROUND_STEPS : ROUND_STEPS / 4;
    return greater(rint(wide * steps), 1) / steps;
}

static struct ba_stroke *find_stroke(const struct layout *t, const struct ba_look *l,
                                     const struct ba_cell *c, struct ba_shape *shape,
                                     double m[3][3], double grow[2], int ord[2])
{
    ASS_Renderer *r = t->r;
    struct ba_desk *desk = t->desk;
    double px = t->s->border_x * l->border_x, py = t->s->border_y * l->border_y;
    // A glow is often made of dozens of nearly invisible borders that grow or shrink. In
    // whole pixels each is found again in the next frames, and nobody sees the difference.
    if ((l->c[2] & 0xff) >= FAINT) {
        px = px > 0 ? greater(rint(px), 1) : px;
        py = py > 0 ? greater(rint(py), 1) : py;
    }
    double bx = 64 * px / c->sx / r->par;
    double by = 64 * py / c->sy;
    grow[0] = bx;
    grow[1] = by;
    double dx = ((double) shape->box.x1 - shape->box.x0) / 2 + bx + 64;
    double dy = ((double) shape->box.y1 - shape->box.y0) / 2 + by + 64;
    double w = 1 / greater(1 - fabs(m[2][0]) * dx - fabs(m[2][1]) * dy, MIN_Z);
    double reach = greater(fabs(m[0][0]) * dx + fabs(m[0][1]) * dy,
                        fabs(m[1][0]) * dx + fabs(m[1][1]) * dy) * w;
    w *= 128;
    frexp(w * (greater(fabs(m[0][0]), fabs(m[1][0])) + fabs(m[2][0]) * reach), &ord[0]);
    frexp(w * (greater(fabs(m[0][1]), fabs(m[1][1])) + fabs(m[2][1]) * reach), &ord[1]);
    bx = ldexp(bx, ord[0]);
    by = ldexp(by, ord[1]);
    if (moving(t->s)) {
        bx = even_border(bx);
        by = even_border(by);
    }
    if (!(bx < BA_COORD_MAX && by < BA_COORD_MAX))
        return NULL;
    struct stroke_key key = {shape->id, ord[0], ord[1],
                             ba_lrint(bx / STROKE_UNIT), ba_lrint(by / STROKE_UNIT),
                             64};
    if (!key.bx && !key.by)
        return NULL;
    bool fresh;
    struct ba_stroke *s = ba_map_get(&r->strokes, &key, sizeof(key), r->frame, &fresh);
    if (fresh) {
        s->id = ba_new_id(r);
        s->src = shape;
        if (shape->o.n_pts >= LONG_LINE)
            ba_map_brief(s);
        // Also thick ones: what the proof in stroke_job() saves later is less than it takes
        // when the size is another one in the next frame.
        s->brief = t->s->until <= t->s->now + 1 || t->s->event->Duration <= BRIEF_EVENT;
        s->tol = key.tol;
        s->sx = ldexp(1, ord[0]);
        s->sy = ldexp(1, ord[1]);
        s->bx = key.bx * STROKE_UNIT;
        s->by = key.by * STROKE_UNIT;
        ba_map_publish(&r->strokes, s);
        struct ba_stroke **job = ba_push(&desk->stroke_jobs);
        if (job)
            *job = s;
    }
    return s;
}

static int draw_flags(const struct ba_look *l, int effect)
{
    int flags = 0;
    bool see_through = (l->c[0] & 0xff) == 0xff;
    if (l->border_style == 3)
        flags |= MASK_BOX;
    if (l->border_x || l->border_y)
        flags |= MASK_BORDER;
    if (l->shadow_x || l->shadow_y) {
        flags |= MASK_SHADOW;
        if (effect >= FX_KF || !see_through || l->border_style == 3)
            flags |= MASK_FILL_IN_SHADOW;
    }
    if (!(flags & (MASK_BORDER | MASK_FILL_IN_SHADOW)))
        flags &= ~MASK_SHADOW;
    if (((flags & MASK_BORDER) && !(l->c[0] & 0xff) && !(l->c[1] & 0xff) && !l->fade) ||
        l->border_style == 3)
        flags |= MASK_FILL_IN_BORDER;
    return flags;
}

static int blur_step(double sigma)
{
    return ba_lrint(log1p(sigma / 32) * 256);
}

static struct ba_filter make_filter(const struct layout *t, const struct ba_look *l, int flags)
{
    double k = 2 / sqrt(log(256));
    double sx = l->blur * t->s->blur_x * k, sy = l->blur * t->s->blur_y * k;
    struct ba_filter f = {flags, l->be, blur_step(sx), blur_step(sy), 0, 0};
    if (flags & MASK_SHADOW) {
        double x = l->shadow_x * t->s->border_x, y = l->shadow_y * t->s->border_y;
        f.shadow_x = ba_lrint(sx > 3 ? rint(x) * 8 : x * 8);
        f.shadow_y = ba_lrint(sy > 3 ? rint(y) * 8 : y * 8);
    }
    return f;
}

static double left_edge(const struct ba_shape *s, double m[3][3], double best)
{
    for (int i = 0; i < s->o.n_pts; i++) {
        double x = s->o.pts[i].x, y = s->o.pts[i].y;
        double z = greater(m[2][0] * x + m[2][1] * y + m[2][2], MIN_Z);
        best = lesser((m[0][0] * x + m[0][1] * y + m[0][2]) / z, best);
    }
    return best;
}

static double glyph_left(const struct ba_item *it)
{
    double m[3][3];
    memcpy(m, it->fill, sizeof(m));
    return left_edge(it->shape, m, 1e9);
}

static double blur_sigma(int step)
{
    return ba_sigma(step);
}

static double pixel_scale(double m[3][3], struct ba_rect box, double sigma)
{
    double z = 1e9, s = 0;
    for (int i = 0; i < 4; i++) {
        double x = i & 1 ? box.x1 : box.x0, y = i & 2 ? box.y1 : box.y0;
        z = lesser(z, m[2][0] * x + m[2][1] * y + m[2][2]);
    }
    for (int j = 0; j < 2; j++)
        s = greater(s, sqrt(m[0][j] * m[0][j] + m[1][j] * m[1][j]));
    return s / greater(z, MIN_Z) / (1 + sigma);
}

#define KEPT_LETTERS 200    // pixels

struct drawer {
    struct layout *t;
    struct ba_sprite *sp;
    struct ba_dvec dev, center;
    double dev_x;
    struct ba_draw *cur;
    struct bounds box;
    struct ba_dvec nudge, drift;
    double steps, steps_x, steps_y, rim_steps;
    int want;
    bool text;
    double left;
    int32_t timing;
};

static struct ba_dvec snap(struct ba_dvec at, double x, double y)
{
    return (struct ba_dvec) {rint(at.x * x) / x - at.x, rint(at.y * y) / y - at.y};
}

static bool add_item(struct drawer *d, const struct ba_cell *c, const struct ba_glyph *g)
{
    struct layout *t = d->t;
    ASS_Renderer *r = t->r;
    struct ba_desk *desk = t->desk;
    const struct ba_look *l = &desk->looks.v[c->look];
    int flags = d->cur->filter.flags;
    struct ba_shape *shape = g->shape;
    bool box = flags & MASK_BOX;
    if (!d->want || !shape || !shape->valid || (!shape->o.n_pts && !box) || c->cp == '\n')
        return true;

    struct ba_dvec shift = {
        g->x + ba_d6(d->dev.x - d->center.x + l->shadow_x * t->s->border_x / r->par),
        g->y + ba_d6(d->dev.y - d->center.y + l->shadow_y * t->s->border_y),
    };
    struct ba_dvec pos = {
        ba_d6(d->dev_x + g->x / 64.0 * r->par), ba_d6(d->dev.y) + g->y,
    };
    struct ba_item it = {.shape = shape};
    double base[3][3];
    look_matrix(t, l, c, shift, pos, base);
    scale_matrix(it.fill, base, c->sx, c->sy, 0, c->dy);
    struct ba_dvec center;
    if (!center_matrix(it.fill, shape->box, &center))
        return true;

    if (!d->cur->n) {
        d->nudge = snap(center, d->steps_x, d->steps_y);
        d->cur->x = ba_floor(center.x + d->nudge.x);
        d->cur->y = ba_floor(center.y + d->nudge.y);
        struct ba_dvec far = snap(center, lesser(d->rim_steps, d->steps_x), lesser(d->rim_steps, d->steps_y));
        d->cur->rim_x = ba_floor(center.x + far.x);
        d->cur->rim_y = ba_floor(center.y + far.y);
        d->drift = (struct ba_dvec) {far.x - d->nudge.x, far.y - d->nudge.y};
    }
    slide(it.fill, d->nudge.x, d->nudge.y);
    if (d->cur->effect == FX_KF)
        d->left = lesser(glyph_left(&it), d->left);

    int ox = d->cur->x, oy = d->cur->y;
    key_int(&desk->key, shape->id);
    key_corners(&desk->key, it.fill, shape->box, ox, oy, d->steps);
    double grow[2] = {0, 0};
    if (box) {
        struct sizing z = size_look(t, c->look);
        double fx = c->sx * z.fix, fy = c->sy * z.fix;
        if (c->drawing >= 0) {
            fx = l->scale_x;
            fy = l->scale_y;
        }
        double bx = greater(64, 64 * l->border_x * t->s->border_x / r->par * fx);
        double by = greater(64, 64 * l->border_y * t->s->border_y * fy);
        double w = (c->hsp + g->ax) * fx, h = (c->asc + c->desc) * fy;
        scale_matrix(it.edge, base, (w + 2 * bx) / 64, (h + 2 * by) / 64, -bx, -by - c->asc);
        struct ba_dvec skip;
        struct ba_rect unit = {0, 0, 64, 64};
        if (!center_matrix(it.edge, unit, &skip))
            return true;
        slide(it.edge, d->nudge.x, d->nudge.y);
        key_corners(&desk->key, it.edge, unit, ox, oy, d->steps);
        cover(&d->box, it.edge, 0, 0, 64, 64);
    } else if (flags & MASK_BORDER) {
        int ord[2];
        it.round = round_border(t, l, c, &d->cur->filter, shape, it.fill, grow);
        it.stroke = it.round ? NULL : find_stroke(t, l, c, shape, it.fill, grow, ord);
        uint32_t id = it.stroke ? it.stroke->id : it.round ? 1u << 31 | (uint32_t) (it.round * ROUND_STEPS) : 0;
        double rim[3][3];
        memcpy(rim, it.fill, sizeof(rim));
        slide(rim, d->drift.x, d->drift.y);
        if (it.stroke)
            scale_matrix(it.edge, rim, ldexp(1, -ord[0]), ldexp(1, -ord[1]), 0, 0);
        key_int(&desk->key, id);
        if (d->rim_steps < 8) {
            key_int(&desk->rim_key, shape->id);
            key_int(&desk->rim_key, id);
            key_corners(&desk->rim_key, rim, shape->box, d->cur->rim_x, d->cur->rim_y,
                        d->rim_steps);
        }
    }
    cover(&d->box, it.fill, shape->box.x0 - grow[0], shape->box.y0 - grow[1],
          shape->box.x1 + grow[0], shape->box.y1 + grow[1]);
    struct ba_item *slot = ba_push(&desk->items);
    if (!slot)
        return false;
    *slot = it;
    d->cur->n++;
    return true;
}

static int grid(double v)
{
    return ba_floor(v / CROP_GRID) * CROP_GRID;
}

static bool fit_crop(struct drawer *d)
{
    ASS_Renderer *r = d->t->r;
    struct ba_draw *w = d->cur;
    double pad_x = 3 * blur_sigma(w->filter.blur_x) + w->filter.be + 2;
    double pad_y = 3 * blur_sigma(w->filter.blur_y) + w->filter.be + 2;
    double sx = w->filter.shadow_x / 8.0, sy = w->filter.shadow_y / 8.0;
    struct ba_rect see = {0, 0, r->width, r->height};
    if (!d->sp->clip_inverse)
        see = d->sp->clip;
    struct bounds b = d->box;
    if (b.x0 - pad_x + lesser(sx, 0) >= see.x1 || b.x1 + pad_x + greater(sx, 0) <= see.x0)
        return false;
    if (!d->sp->collides &&
        (b.y0 - pad_y + lesser(sy, 0) >= see.y1 || b.y1 + pad_y + greater(sy, 0) <= see.y0))
        return false;
    w->box = (struct ba_rect) {
        ba_floor(b.x0 - pad_x + lesser(sx, 0)) - w->x - 1, ba_floor(b.y0 - pad_y + lesser(sy, 0)) - w->y - 1,
        ceil(b.x1 + pad_x + greater(sx, 0)) - w->x + 1, ceil(b.y1 + pad_y + greater(sy, 0)) - w->y + 1,
    };
    w->crop = (struct ba_rect) {-(1 << 20), -(1 << 20), 1 << 20, 1 << 20};
    // A line of text that flies through the picture is drawn whole once and then only moved.
    if (w->moves && (b.x1 - b.x0) * (b.y1 - b.y0) <= SMALL_ENOUGH * r->width * r->height)
        return true;
    struct bounds on = {
        -pad_x - greater(sx, 0), -pad_y - greater(sy, 0),
        r->width + pad_x - lesser(sx, 0), r->height + pad_y - lesser(sy, 0),
    };
    double wide = lesser(b.x1, on.x1) - greater(b.x0, on.x0);
    double tall = lesser(b.y1, on.y1) - greater(b.y0, on.y0);
    if (d->sp->collides ? tall < r->height * 1.5 + 64 && wide < r->width * 1.5 + 64 :
        wide * tall > WORTH_CROP * (b.x1 - b.x0) * (b.y1 - b.y0))
        return true;
    w->crop.x0 = grid(on.x0 - w->x);
    w->crop.y0 = grid(on.y0 - w->y);
    w->crop.x1 = grid(on.x1 - w->x) + CROP_GRID;
    w->crop.y1 = grid(on.y1 - w->y) + CROP_GRID;
    return true;
}

static double finest_sigma(const struct ba_filter *f)
{
    return blur_sigma(f->blur_x < f->blur_y ? f->blur_x : f->blur_y);
}

static struct ba_glow *find_glow(struct ba_desk *desk, const struct ba_item *it, const struct ba_draw *w)
{
    ASS_Renderer *r = desk->r;
    double m[3][3];
    memcpy(m, it->fill, sizeof(m));
    slide(m, -w->x, -w->y);
    desk->rim_key.n = 0;
    key_int(&desk->rim_key, it->shape->id);
    key_corners(&desk->rim_key, m, it->shape->box, 0, 0, 8);
    bool fresh;
    struct ba_glow *g = ba_map_get(&r->glows, desk->rim_key.v, desk->rim_key.n, r->frame, &fresh);
    if (fresh)
        ba_map_publish(&r->glows, g);
    int want = ceil(it->round) + 1, had = __atomic_load_n(&g->want, __ATOMIC_RELAXED);
    while (had < want && !__atomic_compare_exchange_n(&g->want, &had, want, false, __ATOMIC_RELAXED,
                                                      __ATOMIC_RELAXED));
    if (want > g->made && !__atomic_exchange_n(&g->queued, 1, __ATOMIC_ACQ_REL)) {
        g->lod = it->lod;
        memcpy(g->m, m, sizeof(m));
        struct ba_glow **job = ba_push(&desk->glow_jobs);
        if (job)
            *job = g;
        else
            g->queued = 0;
    }
    return g;
}

void ba_pick_lods(struct ba_desk *desk, struct ba_item *items, const struct ba_draw *w)
{
    if (w->cast) {
        ba_find_letters(desk, items, w);
        return;
    }
    double sigma = finest_sigma(&w->filter);
    bool sharp = (w->filter.flags & (MASK_BORDER | MASK_BOX)) == MASK_BORDER;
    for (int i = 0; i < w->n; i++) {
        struct ba_item *it = &items[i];
        double scale = pixel_scale(it->fill, it->shape->box, sharp ? 0 : sigma);
        it->lod = ba_find_lod(desk, it->shape->id, 0, &it->shape->o, scale, false);
        it->glow = it->round ? find_glow(desk, it, w) : NULL;
        if (!it->stroke || (w->rim && !w->fresh_rim))
            continue;
        scale = pixel_scale(it->fill, it->shape->box, sigma);
        scale /= lesser(it->stroke->sx, it->stroke->sy);
        for (int k = 0; k < 2; k++) {
            if (!it->stroke->ready || it->stroke->o[k].n_pts)
                it->edge_lod[k] = ba_find_lod(desk, it->stroke->id, k, &it->stroke->o[k], scale,
                                              it->stroke->brief);
        }
    }
}

static void find_rim(ASS_Renderer *r, struct ba_desk *desk, struct ba_draw *w)
{
    key_int(&desk->rim_key, w->filter.be);
    key_int(&desk->rim_key, w->filter.blur_x);
    key_int(&desk->rim_key, w->filter.blur_y);
    w->rim = ba_map_get(&r->rims, desk->rim_key.v, desk->rim_key.n, r->frame, &w->fresh_rim);
    if (w->fresh_rim)
        ba_map_publish(&r->rims, w->rim);
}

static void finish_draw(struct drawer *d)
{
    ASS_Renderer *r = d->t->r;
    struct ba_desk *desk = d->t->desk;
    struct ba_draw *w = d->cur;
    if (!w)
        return;
    bool round = false;
    for (int i = 0; i < w->n; i++)
        round |= desk->items.v[w->first + i].round > 0;
    w->cast = moving(d->t->s) && w->n && !round && ba_letters_fit(desk, desk->items.v + w->first, w);
    if (desk->ahead)
        ba_pick_lods(desk, desk->items.v + w->first, w);
    if (!w->n || desk->ahead || !fit_crop(d)) {
        desk->items.n = w->first;
        desk->draws.n--;
        return;
    }
    if (w->effect == FX_KF)
        w->brk = lround(d->left + d->timing / 64.0 * r->par);
    key_int(&desk->key, d->want | w->cast << 8);
    for (size_t i = 0; i < sizeof(w->filter) / 4; i++)
        key_int(&desk->key, ((int *) &w->filter)[i]);
    bool whole = w->crop.x0 == -(1 << 20);
    if (!whole) {
        for (int i = 0; i < 4; i++)
            key_int(&desk->key, ((int *) &w->crop)[i]);
    }
    bool fresh;
    w->mask = ba_map_get(&r->masks, desk->key.v, desk->key.n, r->frame, &fresh);
    if (fresh) {
        w->mask->id = ba_new_id(r);
        w->fresh = true;
        // Letters often come back, if not in the next frame; the drawings of a sign do not.
        if (!d->text || d->box.x1 - d->box.x0 > KEPT_LETTERS || d->box.y1 - d->box.y0 > KEPT_LETTERS)
            ba_map_brief(w->mask);
        ba_map_publish(&r->masks, w->mask);
        if (whole && !round && !w->cast && desk->rim_key.n && (d->want & 6) && !r->want_scene)
            find_rim(r, desk, w);
        ba_pick_lods(desk, desk->items.v + w->first, w);
    }
}

static double soft_steps(double sigma)
{
    double steps = 1;
    while (steps < 8 && sigma * steps < SIGMA_STEPS)
        steps *= 2;
    return steps;
}

static int seen_parts(const struct ba_draw *w)
{
    bool fill = w->effect || (w->c[0] & 0xff) != 0xff;
    return fill | ((w->c[2] & 0xff) != 0xff) << 1 | ((w->c[3] & 0xff) != 0xff) << 2;
}

static void paint(struct ba_draw *w, const struct ba_look *l)
{
    for (int i = 0; i < 4; i++)
        w->c[i] = ba_fade(l->c[i], l->fade);
    // 1 of 255 is not seen, but may cost a whole outline
    for (int i = 0; i < 4; i++)
        w->c[i] |= (w->c[i] & 0xff) == 0xfe;
    if (w->reset) {
        uint32_t first = w->c[0];
        w->c[0] = w->c[1];
        w->c[1] = first;
    }
}

bool ba_repaint(struct ba_draw *w, const struct ba_look *looks)
{
    const struct ba_look *l = &looks[w->look];
    paint(w, l);
    return draw_flags(l, w->effect) == w->filter.flags && seen_parts(w) == w->want;
}

// Nobody sees half a pixel in what moves FLYING pixels in 40 ms, or a quarter of one at
// half the speed. The picture then serves for the next frames too.
static double flying_steps(double speed)
{
    return 40 * speed >= FLYING ? 1 : 40 * speed >= FLYING * 0.45 ? 2 :
           40 * speed >= FLYING * 0.22 ? 4 : 8;
}

static bool start_draw(struct drawer *d, const struct ba_cell *c)
{
    struct ba_desk *desk = d->t->desk;
    const struct ba_look *l = &desk->looks.v[c->look];
    d->cur = ba_push(&desk->draws);
    if (!d->cur)
        return false;
    *d->cur = (struct ba_draw) {
        .first = desk->items.n,
        .filter = make_filter(d->t, l, draw_flags(l, c->effect)),
        .effect = c->effect,
        .brk = c->timing > 0,
        .look = c->look,
        .reset = c->reset,
    };
    paint(d->cur, l);
    if (d->t->s->look.border_style == 4)
        d->cur->c[3] |= 0xff;
    d->box = (struct bounds) {1e9, 1e9, -1e9, -1e9};
    d->left = 1e9;
    d->timing = c->timing;
    int flags = d->cur->filter.flags;
    double steps = soft_steps(finest_sigma(&d->cur->filter));
    bool sharp = (flags & MASK_BORDER) && !(flags & MASK_BOX);
    double fine = sharp ? 8 : steps;
    d->steps = fine;
    double most = flying_steps(hypot(d->t->s->speed_x * d->t->s->screen_x,
                                     d->t->s->speed_y * d->t->s->screen_y));
    // Text that shakes, a new line for each frame: a quarter of a pixel is not to be seen
    // there, and the same letters are found again much more often.
    d->text = c->drawing < 0;
    if (d->text && d->t->s->event->Duration <= BRIEF_EVENT)
        most = lesser(most, 4);
    d->steps_x = d->steps_y = lesser(fine, most);
    d->rim_steps = steps;
    d->cur->moves = d->t->s->speed_x > 0 || d->t->s->speed_y > 0;
    d->want = d->cur->want = desk->ahead ? 7 : seen_parts(d->cur);
    d->sp->varies |= !d->want || c->effect;
    desk->key.n = desk->rim_key.n = 0;
    return true;
}

static bool add_draws(struct layout *t, struct ba_sprite *sp, struct ba_dvec dev)
{
    ASS_Renderer *r = t->r;
    struct ba_desk *desk = t->desk;
    struct drawer d = {.t = t, .sp = sp, .dev = dev};
    d.dev_x = (dev.x - r->set.left) * r->par + r->set.left;
    if (t->s->has_origin) {
        d.center.x = pos_x(r, t->s->org_x);
        d.center.y = pos_y(r, t->s->org_y);
    } else {
        base_point(t, &d.center.x, &d.center.y);
        d.center.x += dev.x;
        d.center.y += dev.y;
    }
    bool fresh_run = true;
    for (int i = 0; i < t->n; i++) {
        const struct ba_cell *c = &t->cells[i];
        fresh_run |= c->run_start;
        if (c->skip)
            continue;
        if (fresh_run) {
            finish_draw(&d);
            if (!start_draw(&d, c))
                return false;
        }
        fresh_run = false;
        for (int k = 0; k < c->n; k++) {
            if (!add_item(&d, c, &desk->glyphs.v[c->first + k]))
                return false;
        }
    }
    finish_draw(&d);
    return true;
}

static void find_clip_mask(struct layout *t, struct ba_sprite *sp)
{
    const struct ba_eval *s = t->s;
    ASS_Renderer *r = t->r;
    struct ba_desk *desk = t->desk;
    if (!s->vclip)
        return;
    struct ba_shape *shape = ba_drawing_shape(desk, s->vclip, s->vclip_len);
    if (!shape || !shape->valid)
        return;
    if (desk->ahead)
        return;
    double k = drawing_unit(s->vclip_scale) / 64;
    struct {
        double sx, sy;
        int id, left, top, w, h, pad;
    } key = {s->screen_x * k, s->screen_y * k, shape->id, r->set.left, r->set.top,
             r->width, r->height, 0};
    bool fresh;
    struct ba_clip_mask *m = ba_map_get(&r->clips, &key, sizeof(key), r->frame, &fresh);
    if (!m)
        return;
    // the shape may have been made anew since
    __atomic_store_n(&m->src, &shape->o, __ATOMIC_RELAXED);
    sp->vclip = m;
    sp->vclip_inverse = s->vclip_inverse;
    if (!fresh)
        return;
    m->id = ba_new_id(r);
    m->tol = CLIP_DETAIL;
    m->m[0][0] = key.sx;
    m->m[1][1] = key.sy;
    m->m[0][2] = key.left;
    m->m[1][2] = key.top;
    m->m[2][2] = 1;
    ba_map_publish(&r->clips, m);
}

static bool unseen(const struct ba_eval *s)
{
    const struct ba_desk *desk = s->desk;
    if (desk->ahead || s->collides || s->look.border_style == 4)
        return false;
    for (int i = 0; i < desk->looks.n; i++) {
        const struct ba_look *l = &desk->looks.v[i];
        if (l->fade >= 255)
            continue;
        if ((l->c[0] & l->c[2] & l->c[3] & 0xff) != 0xff)
            return false;
    }
    for (int i = 0; i < desk->cells.n; i++) {
        if (desk->cells.v[i].effect)
            return false;
    }
    return true;
}

bool ba_layout_event(struct ba_eval *s)
{
    ASS_Renderer *r = s->r;
    struct ba_desk *desk = s->desk;
    if (unseen(s)) {
        s->until = s->hidden_until;
        struct ba_sprite *none = ba_push(&desk->sprites);
        if (none)
            *none = (struct ba_sprite) {.first = desk->draws.n, .dir = 1, .varies = true};
        return none;
    }
    struct layout t = {.r = r, .desk = desk, .s = s, .cells = desk->cells.v, .n = desk->cells.n};
    t.whole_text = s->encoding == -1 ||
                   (r->track->parser_priv->features & 1u << ASS_FEATURE_WHOLE_TEXT_LAYOUT);
    find_runs(&t);
    if (!find_levels(&t) || !shape_cells(&t) || !measure_cells(&t))
        return false;

    int margin_l = pick_margin(s->event->MarginL, s->style->MarginL);
    int margin_r = pick_margin(s->event->MarginR, s->style->MarginR);
    double left = margin_x(s, margin_l, false);
    double room = margin_x(s, r->track->PlayResX - margin_r, true) - left;
    wrap(&t, room);
    while (s->wrap != 1 && balance_pass(&t))
        continue;
    trim(&t);
    if (!measure_lines(&t))
        return false;
    karaoke(&t);
    if (!reorder(&t))
        return false;
    align(&t, room);
    find_box(&t);
    shear(&t);
    struct ba_dvec dev = place(&t, left);

    struct ba_sprite sp = {
        .first = desk->draws.n,
        .top = dev.y - desk->lines.v[0].asc - t.pad_top,
        .height = t.height + t.pad_bottom + t.pad_top,
        .left = (dev.x + t.x0) * r->par - t.pad_x + 0.5,
        .width = (t.x1 - t.x0) * r->par + 2 * t.pad_x + 0.5,
        .dir = (s->alignment & 12) == VALIGN_SUB ? -1 : 1,
        .collides = s->collides,
        .varies = s->look.border_style == 4,
    };
    place_clip(&t, &sp);
    if (!add_draws(&t, &sp, dev))
        return false;
    sp.n = desk->draws.n - sp.first;
    if (sp.n || desk->ahead)
        find_clip_mask(&t, &sp);
    if (s->look.border_style == 4) {
        sp.background = true;
        sp.back_color = ba_fade(s->look.c[3], s->look.fade);
        sp.back_x = s->look.shadow_x > 0 ? lround(s->look.shadow_x * s->border_x) : 0;
        sp.back_y = s->look.shadow_y > 0 ? lround(s->look.shadow_y * s->border_y) : 0;
    }
    struct ba_sprite *slot = ba_push(&desk->sprites);
    if (slot)
        *slot = sp;
    return slot;
}
