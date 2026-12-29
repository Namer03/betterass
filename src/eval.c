#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "num.h"
#include "render.h"

struct ba_vec ba_layout_res(const ASS_Renderer *r)
{
    const ASS_Track *t = r->track;
    const struct ba_settings *set = &r->set;
    if (t->LayoutResX > 0 && t->LayoutResY > 0)
        return (struct ba_vec) {t->LayoutResX, t->LayoutResY};
    if (set->storage_w > 0 && set->storage_h > 0)
        return (struct ba_vec) {set->storage_w, set->storage_h};
    if (set->par <= 0 || set->par == 1 || !r->content_w || !r->content_h)
        return (struct ba_vec) {t->PlayResX, t->PlayResY};
    if (set->par > 1) {
        long w = lround((double) t->PlayResY * r->content_w / r->content_h / set->par);
        return (struct ba_vec) {w > 1 ? w : 1, t->PlayResY};
    }
    long h = lround((double) t->PlayResX * r->content_h / r->content_w * set->par);
    return (struct ba_vec) {t->PlayResX, h > 1 ? h : 1};
}

static void update_font(struct ba_eval *s)
{
    unsigned bold = s->look.bold, italic = s->look.italic;
    if (s->look.bold == 1 || s->look.bold == -1)
        bold = 700;
    else if (s->look.bold <= 0)
        bold = 400;
    if (s->look.italic == 1)
        italic = 100;
    else if (s->look.italic <= 0)
        italic = 0;

    ASS_Renderer *r = s->r;
    struct ba_desk *desk = s->desk;
    if (desk->last_font.frame == r->frame && desk->last_font.family == s->family &&
        desk->last_font.len == s->family_len && desk->last_font.bold == (int) bold &&
        desk->last_font.italic == (int) italic) {
        s->look.font = desk->last_font.font;
        return;
    }
    desk->key.n = 0;
    if (!ba_vec_reserve(&desk->key, s->family_len + 8, 1))
        return;
    memcpy(desk->key.v, &bold, 4);
    memcpy(desk->key.v + 4, &italic, 4);
    memcpy(desk->key.v + 8, s->family, s->family_len);
    bool fresh;
    struct ba_font **slot = ba_map_get(&r->fonts_by_name, desk->key.v, s->family_len + 8,
                                       r->frame, &fresh);
    if (fresh) {
        ba_fonts_lock(r->fonts);
        *slot = ba_font_get(r->fonts, s->family, s->family_len, bold, italic);
        ba_fonts_unlock(r->fonts);
        ba_map_publish(&r->fonts_by_name, slot);
    }
    s->look.font = slot ? *slot : NULL;
    desk->last_font.family = s->family;
    desk->last_font.len = s->family_len;
    desk->last_font.bold = bold;
    desk->last_font.italic = italic;
    desk->last_font.font = s->look.font;
    desk->last_font.frame = r->frame;
}

static void mix_style(struct ba_eval *s, ASS_Style *from)
{
    ASS_Renderer *r = s->r;
    const ASS_Style *user = &r->user_style;
    ASS_Style *st = &s->mixed;
    int bits = r->set.overrides;
    *st = *from;
    s->font_scaled = !s->explicit || !(bits & ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE);
    if (s->explicit)
        bits = 0;
    if (bits & ASS_OVERRIDE_BIT_STYLE)
        bits |= ASS_OVERRIDE_BIT_FONT_NAME | ASS_OVERRIDE_BIT_FONT_SIZE_FIELDS |
                ASS_OVERRIDE_BIT_COLORS | ASS_OVERRIDE_BIT_BORDER |
                ASS_OVERRIDE_BIT_ATTRIBUTES;
    if (bits & ASS_OVERRIDE_FULL_STYLE)
        *st = *user;

    double scale = r->track->PlayResY / 288.0;
    if (bits & ASS_OVERRIDE_BIT_FONT_SIZE_FIELDS) {
        st->FontSize = user->FontSize * scale;
        st->Spacing = user->Spacing * scale;
        st->ScaleX = user->ScaleX;
        st->ScaleY = user->ScaleY;
    }
    if (bits & ASS_OVERRIDE_BIT_FONT_NAME)
        st->FontName = user->FontName;
    if (bits & ASS_OVERRIDE_BIT_COLORS) {
        st->PrimaryColour = user->PrimaryColour;
        st->SecondaryColour = user->SecondaryColour;
        st->OutlineColour = user->OutlineColour;
        st->BackColour = user->BackColour;
    }
    if (bits & ASS_OVERRIDE_BIT_ATTRIBUTES) {
        st->Bold = user->Bold;
        st->Italic = user->Italic;
        st->Underline = user->Underline;
        st->StrikeOut = user->StrikeOut;
    }
    if (bits & ASS_OVERRIDE_BIT_BORDER) {
        st->BorderStyle = user->BorderStyle;
        st->Outline = user->Outline * scale;
        st->Shadow = user->Shadow * scale;
    }
    if (bits & ASS_OVERRIDE_BIT_BLUR)
        st->Blur = user->Blur * scale;
    if (bits & ASS_OVERRIDE_BIT_ALIGNMENT)
        st->Alignment = user->Alignment;
    if (bits & ASS_OVERRIDE_BIT_JUSTIFY)
        st->Justify = user->Justify;
    if (bits & ASS_OVERRIDE_BIT_MARGINS) {
        st->MarginL = user->MarginL;
        st->MarginR = user->MarginR;
        st->MarginV = user->MarginV;
    }
    if (!st->FontName)
        st->FontName = from->FontName;
    s->style = st;
}

static void update_scale(struct ba_eval *s)
{
    ASS_Renderer *r = s->r;
    double w = r->content_w, h = r->content_h;
    if (!s->explicit && r->set.use_margins) {
        w = r->fit_w;
        h = r->fit_h;
    }
    double k = s->font_scaled ? r->set.font_scale : 1;
    struct ba_vec res = ba_layout_res(r);
    s->screen_x = w / r->track->PlayResX * k;
    s->screen_y = h / r->track->PlayResY * k;
    s->blur_x = w / res.x * k;
    s->blur_y = h / res.y * k;
    s->border_x = r->track->ScaledBorderAndShadow ? s->screen_x : s->blur_x;
    s->border_y = r->track->ScaledBorderAndShadow ? s->screen_y : s->blur_y;
}

static void set_family(struct ba_eval *s, const char *name, int len)
{
    s->family = name ? name : "";
    s->family_len = name ? len : 0;
}

static void reset_look(struct ba_eval *s, ASS_Style *from)
{
    mix_style(s, from ? from : &s->r->track->styles[s->event->Style]);
    update_scale(s);
    const ASS_Style *st = s->style;
    set_family(s, st->FontName, st->FontName ? strlen(st->FontName) : 0);
    s->look = (struct ba_look) {
        .font_size = st->FontSize,
        .scale_x = st->ScaleX, .scale_y = st->ScaleY,
        .hspacing = st->Spacing,
        .border_x = st->Outline, .border_y = st->Outline,
        .shadow_x = st->Shadow, .shadow_y = st->Shadow,
        .frz = st->Angle,
        .blur = st->Blur,
        .c = {st->PrimaryColour, st->SecondaryColour, st->OutlineColour, st->BackColour},
        .border_style = st->BorderStyle,
        .bold = st->Bold, .italic = st->Italic,
        .deco = (st->Underline ? DECO_UNDERLINE : 0) | (st->StrikeOut ? DECO_STRIKE : 0),
        .fade = s->look.fade,
    };
    s->encoding = st->Encoding;
    update_font(s);
}

static void start_effect(struct ba_eval *s)
{
    ASS_Renderer *r = s->r;
    const char *fx = s->event->Effect;
    if (!fx || !*fx)
        return;
    int v[4], n = 0;
    for (const char *p = fx; n < 4 && (p = strchr(p, ';'));)
        v[n++] = atoi(++p);

    struct ba_vec res = ba_layout_res(r);
    double t = s->now - s->event->Start;
    if (!strncmp(fx, "Banner;", 7)) {
        if (n < 1)
            return;
        double scale = (double) res.x / r->track->PlayResX;
        s->scroll = n >= 2 && v[1] ? SCROLL_LR : SCROLL_RL;
        s->scroll_shift = t / ((int) fmax(v[0] / scale, 1) * scale);
        s->evt |= EVT_HSCROLL;
        s->collides = false;
        s->wrap = 2;
        return;
    }
    bool up = !strncmp(fx, "Scroll up;", 10);
    if ((!up && strncmp(fx, "Scroll down;", 12)) || n < 3)
        return;
    double scale = (double) res.y / r->track->PlayResY;
    s->scroll = up ? SCROLL_BT : SCROLL_TB;
    s->scroll_shift = t / ((int) fmax(v[2] / scale, 1) * scale);
    s->scroll_y0 = v[0] < v[1] ? v[0] : v[1];
    s->scroll_y1 = v[0] < v[1] ? v[1] : v[0];
    s->evt |= EVT_VSCROLL;
    s->collides = false;
}

static double anim_power(struct ba_eval *s, int anim)
{
    if (anim < 0)
        return 1;
    const struct ba_anim *a = &s->prog->anims[anim];
    int32_t t1 = a->t1, t2 = a->t2 ? a->t2 : s->event->Duration;
    int32_t t = s->now - s->event->Start;
    if (t < t1) {
        ba_steady(s, t1);
        return 0;
    }
    if (t >= t2)
        return 1;
    ba_unsteady(s);
    double at = (double) (int32_t) ((uint32_t) t - t1) / (int32_t) ((uint32_t) t2 - t1);
    return a->accel == 1 ? at : pow(at, a->accel);
}

static uint32_t swap(uint32_t v)
{
    return v >> 24 | (v >> 8 & 0xff00) | (v << 8 & 0xff0000) | v << 24;
}

static void mix_color(uint32_t *c, uint32_t to, double k)
{
    if (k == 0)
        return;
    if (k == 1) {
        *c = (to & 0xffffff00) | (*c & 0xff);
        return;
    }
    uint32_t a = swap(*c), b = swap(to), out = 0;
    for (uint32_t m = 0xff; m <= 0xff0000; m <<= 8)
        out |= ba_dtoi32((1 - k) * (a & m) + (b & m) * k) & m;
    *c = swap(out) | (*c & 0xff);
}

static void mix_alpha(uint32_t *c, int32_t to, double k)
{
    *c = (*c & 0xffffff00) |
         (uint8_t) ba_dtoi32((1 - k) * (*c & 0xff) + (double) (uint32_t) to * k);
}

static double above(double v, double lo)
{
    return v < lo ? lo : v;
}

static int fade_at(struct ba_eval *s, const struct ba_op *op)
{
    int32_t t1 = op->fade.t[0], t2 = op->fade.t[1], t3 = op->fade.t[2], t4 = op->fade.t[3];
    const int32_t *a = op->fade.a;
    if (op->fade.simple) {
        t1 = 0;
        t4 = s->event->Duration;
        t3 = (uint32_t) t4 - t3;
    }
    long long now = s->now - s->event->Start;
    if (now < t1) {
        ba_steady(s, t1);
        return a[0];
    }
    if (now >= t2 && now < t3) {
        ba_steady(s, t3);
        return a[1];
    }
    if (now >= t4 && now >= t2)
        return a[2];
    ba_unsteady(s);
    bool in = now < t2;
    int32_t from = in ? t1 : t3, to = in ? t2 : t4;
    double k = (double) (int32_t) ((uint32_t) now - from) / (int32_t) ((uint32_t) to - from);
    return in ? a[0] * (1 - k) + a[1] * k : a[1] * (1 - k) + a[2] * k;
}

static void place(struct ba_eval *s, double x, double y)
{
    if (s->evt & EVT_POSITIONED)
        return;
    s->evt |= EVT_POSITIONED;
    s->collides = false;
    s->pos_x = x;
    s->pos_y = y;
}

static void place_moving(struct ba_eval *s, const struct ba_op *op)
{
    int32_t t1 = op->t1, t2 = op->t2, t = s->now - s->event->Start;
    if (t1 <= 0 && t2 <= 0) {
        t1 = 0;
        t2 = s->event->Duration;
    }
    if (t < t1)
        ba_steady(s, t1);
    else if (t < t2)
        ba_unsteady(s);
    if (t > t1 && t < t2 && !(s->evt & EVT_POSITIONED)) {
        s->speed_x = fabs(op->move.x2 - op->move.x1) / ((double) t2 - t1);
        s->speed_y = fabs(op->move.y2 - op->move.y1) / ((double) t2 - t1);
    }
    double k = t <= t1 ? 0 : t >= t2 ? 1 :
               (double) (int32_t) ((uint32_t) t - t1) / (int32_t) ((uint32_t) t2 - t1);
    place(s, k * (op->move.x2 - op->move.x1) + op->move.x1,
          k * (op->move.y2 - op->move.y1) + op->move.y1);
}

static ASS_Style *find_style(ASS_Track *track, const char *name, uint32_t len)
{
    for (int i = track->n_styles - 1; i >= 0; i--) {
        const char *n = track->styles[i].Name;
        if (!strncmp(n, name, len) && !n[len])
            return &track->styles[i];
    }
    return NULL;
}

static void karaoke(struct ba_eval *s, const struct ba_op *op, enum ba_effect fx)
{
    s->effect = fx;
    s->skip_timing += (uint32_t) s->timing;
    s->timing = ba_dtoi32((op->has_arg ? op->d : 100) * 10);
}

static void run_op(struct ba_eval *s, const struct ba_op *op, double k)
{
    struct ba_look *l = &s->look;
    const ASS_Style *st = s->style;
    const uint32_t colors[4] = {
        st->PrimaryColour, st->SecondaryColour, st->OutlineColour, st->BackColour,
    };
    bool arg = op->has_arg;
#define MIX(old) ((old) * (1 - k) + op->d * k)
    switch ((enum ba_opcode) op->code) {
    case OP_XBORD: l->border_x = arg ? above(MIX(l->border_x), 0) : st->Outline; break;
    case OP_YBORD: l->border_y = arg ? above(MIX(l->border_y), 0) : st->Outline; break;
    case OP_BORD:
        l->border_x = arg ? above(MIX(l->border_x), 0) : st->Outline;
        l->border_y = arg ? above(MIX(l->border_y), 0) : st->Outline;
        break;
    case OP_XSHAD: l->shadow_x = arg ? MIX(l->shadow_x) : st->Shadow; break;
    case OP_YSHAD: l->shadow_y = arg ? MIX(l->shadow_y) : st->Shadow; break;
    case OP_SHAD:
        l->shadow_x = arg ? above(MIX(l->shadow_x), 0) : st->Shadow;
        l->shadow_y = arg ? above(MIX(l->shadow_y), 0) : st->Shadow;
        break;
    case OP_FAX: l->fax = arg ? MIX(l->fax) : 0; break;
    case OP_FAY: l->fay = arg ? MIX(l->fay) : 0; break;
    case OP_FRX: l->frx = arg ? MIX(l->frx) : 0; break;
    case OP_FRY: l->fry = arg ? MIX(l->fry) : 0; break;
    case OP_FRZ: l->frz = arg ? MIX(l->frz) : st->Angle; break;
    case OP_FSCX:
        l->scale_x = arg ? above(l->scale_x * (1 - k) + op->d / 100 * k, 0) : st->ScaleX;
        break;
    case OP_FSCY:
        l->scale_y = arg ? above(l->scale_y * (1 - k) + op->d / 100 * k, 0) : st->ScaleY;
        break;
    case OP_FSC:
        l->scale_x = st->ScaleX;
        l->scale_y = st->ScaleY;
        break;
    case OP_FSP: l->hspacing = arg ? MIX(l->hspacing) : st->Spacing; break;
    case OP_FS: {
        double v = !arg ? 0 : op->sel ? l->font_size * (1 + k * op->d / 10) : MIX(l->font_size);
        l->font_size = v <= 0 ? st->FontSize : v;
        break;
    }
    case OP_BLUR: l->blur = arg ? fmin(above(MIX(l->blur), 0), 100) : 0; break;
    case OP_BE: {
        int v = arg ? ba_dtoi32(l->be * (1 - k) + op->d * k + 0.5) : 0;
        l->be = v < 0 ? 0 : v > 127 ? 127 : v;
        break;
    }
    case OP_FN:
        if (arg)
            set_family(s, s->prog->text + op->str.off, op->str.len);
        else
            set_family(s, st->FontName, st->FontName ? strlen(st->FontName) : 0);
        update_font(s);
        break;
    case OP_FE: s->encoding = arg ? op->i : st->Encoding; break;
    case OP_B:
        l->bold = arg && (op->i == 0 || op->i == 1 || op->i >= 100) ? op->i : st->Bold;
        update_font(s);
        break;
    case OP_I:
        l->italic = arg && (op->i == 0 || op->i == 1) ? op->i : st->Italic;
        update_font(s);
        break;
    case OP_U: {
        bool on = arg && (op->i == 0 || op->i == 1) ? op->i : st->Underline;
        l->deco = (l->deco & ~DECO_UNDERLINE) | (on ? DECO_UNDERLINE : 0);
        break;
    }
    case OP_S: {
        bool on = arg && (op->i == 0 || op->i == 1) ? op->i : st->StrikeOut;
        l->deco = (l->deco & ~DECO_STRIKE) | (on ? DECO_STRIKE : 0);
        break;
    }
    case OP_COLOR:
        mix_color(&l->c[op->sel], arg ? op->color : colors[op->sel], arg ? k : 1);
        break;
    case OP_ALPHA:
        if (arg)
            mix_alpha(&l->c[op->sel], op->i, k);
        else
            mix_alpha(&l->c[op->sel], colors[op->sel] & 0xff, 1);
        break;
    case OP_ALPHA_ALL:
        for (int i = 0; i < 4; i++)
            mix_alpha(&l->c[i], arg ? op->i : (int) (colors[i] & 0xff), arg ? k : 1);
        break;
    case OP_ALIGN:
        if (s->aligned)
            break;
        s->aligned = true;
        s->alignment = st->Alignment;
        if (op->sel && op->i >= 1 && op->i <= 9)
            s->alignment = ba_numpad_align(op->i);
        else if (!op->sel && op->i >= 1 && op->i <= 11)
            s->alignment = op->i & 3 ? op->i : 5;
        break;
    case OP_POS: place(s, op->pt[0], op->pt[1]); break;
    case OP_MOVE: place_moving(s, op); break;
    case OP_ORG:
        if (s->has_origin)
            break;
        s->org_x = op->pt[0];
        s->org_y = op->pt[1];
        s->has_origin = true;
        s->collides = false;
        break;
    case OP_FADE:
        if (!s->faded)
            l->fade = fade_at(s, op);
        s->faded = true;
        break;
    case OP_CLIP:
        for (int i = 0; i < 4; i++)
            s->clip[i] = s->clip[i] * (1 - k) + op->rect[i] * k;
        s->clip_inverse = op->sel;
        break;
    case OP_VCLIP:
        if (s->vclip)
            break;
        s->vclip = s->prog->text + op->vclip.text.off;
        s->vclip_len = op->vclip.text.len;
        s->vclip_scale = op->vclip.scale;
        s->vclip_inverse = op->sel;
        break;
    case OP_ANIM: s->collides = false; break;
    case OP_RESET:
        reset_look(s, arg ? find_style(s->r->track, s->prog->text + op->str.off,
                                       op->str.len) : NULL);
        break;
    case OP_KT:
        s->skip_timing = ba_dtoi32(arg ? op->d * 10 : 0);
        s->timing = 0;
        s->reset = true;
        break;
    case OP_KF: karaoke(s, op, FX_KF); break;
    case OP_KO: karaoke(s, op, FX_KO); break;
    case OP_K:  karaoke(s, op, FX_K); break;
    case OP_PBO: s->pbo = op->d; break;
    case OP_P: s->drawing_scale = op->i > 0 ? op->i : 0; break;
    case OP_Q: s->wrap = arg && op->i >= 0 && op->i <= 3 ? op->i : s->r->track->WrapStyle; break;
    }
#undef MIX
}

struct ba_pose ba_pose_of(const struct ba_eval *s)
{
    return (struct ba_pose) {
        s->pos_x, s->pos_y, s->org_x, s->org_y,
        s->screen_x, s->screen_y, s->border_x, s->border_y, s->blur_x, s->blur_y,
        s->scroll_shift, s->vclip, s->vclip_len, s->vclip_scale,
        {s->clip[0], s->clip[1], s->clip[2], s->clip[3]},
        s->scroll_y0, s->scroll_y1, s->evt, s->wrap, s->alignment, s->encoding,
    };
}

static struct ba_cell *add_cell(struct ba_eval *s, uint32_t cp)
{
    struct ba_cell *c = ba_push(&s->desk->cells);
    if (!c)
        return NULL;
    *c = (struct ba_cell) {
        .cp = cp,
        .look = s->desk->looks.n - 1,
        .drawing = -1,
        .effect = s->effect,
        .timing = s->timing,
        .skip_timing = s->skip_timing,
        .reset = s->reset,
    };
    s->effect = FX_NONE;
    s->timing = s->skip_timing = 0;
    s->reset = false;
    return c;
}

static bool same_look(const struct ba_look *a, const struct ba_look *b)
{
    return !memcmp(a, b, offsetof(struct ba_look, fade));
}

static bool add_span(struct ba_eval *s, const struct ba_span *span, int *last_effect)
{
    struct ba_desk *desk = s->desk;
    if (!s->look.font)
        return false;
    struct ba_look *look = ba_push(&desk->looks);
    if (!look)
        return false;
    *look = s->look;
    int first = desk->cells.n, effect = s->effect;
    bool breaks = !first || s->timing || (effect && effect != *last_effect) ||
                  span->drawing.len || desk->cells.v[first - 1].drawing >= 0 ||
                  !same_look(look, look - 1);
    if (effect)
        *last_effect = effect;

    if (span->drawing.len) {
        struct ba_drawing *d = ba_push(&desk->drawings);
        struct ba_cell *c = d ? add_cell(s, 0xfffc) : NULL;
        if (!c)
            return false;
        *d = (struct ba_drawing) {
            .text = s->prog->text + span->drawing.off,
            .len = span->drawing.len,
            .scale = s->drawing_scale,
            .pbo = s->pbo,
        };
        c->drawing = desk->drawings.n - 1;
    }
    const uint32_t *cps = s->prog->cps + span->cp;
    for (uint32_t i = 0; i < span->n_cps; i++) {
        uint32_t cp = cps[i] == BA_SOFT_BREAK ? (s->wrap == 2 ? '\n' : ' ') : cps[i];
        if (!add_cell(s, cp))
            return false;
    }
    desk->cells.v[first].run_start = breaks;
    return true;
}

static bool sets_alpha(int code)
{
    return code == OP_ALPHA || code == OP_ALPHA_ALL || code == OP_FADE;
}

static long long sooner(long long a, long long b)
{
    return a < b ? a : b;
}

bool ba_eval_event(struct ba_eval *s, struct ba_desk *desk, ASS_Event *event,
                   const struct ba_program *prog)
{
    ASS_Renderer *r = desk->r;
    *s = (struct ba_eval) {
        .r = r,
        .desk = desk,
        .event = event,
        .now = desk->ahead ? event->Start : r->now,
        .prog = prog,
        .wrap = r->track->WrapStyle,
        .clip = {0, 0, r->track->PlayResX, r->track->PlayResY},
        .collides = true,
        .until = LLONG_MAX,
        .hidden_until = LLONG_MAX,
    };
    const struct ba_motion *chain = &r->track->parser_priv->motion;
    int number = event - r->track->events;
    if (number >= 0 && number < chain->n) {
        s->speed_x = chain->speed[number][0];
        s->speed_y = chain->speed[number][1];
    }
    start_effect(s);
    if (s->evt)
        ba_unsteady(s);
    s->explicit = s->evt || prog->hard_overrides;
    reset_look(s, NULL);
    s->alignment = s->style->Alignment;
    s->justify = s->style->Justify;

    desk->looks.n = desk->cells.n = desk->drawings.n = desk->glyphs.n = 0;
    int last_effect = FX_NONE, anim = -1;
    double k = 1;
    long long until = s->until, anim_until = LLONG_MAX;
    int32_t t = s->now - event->Start;
    for (uint32_t i = 0; i < prog->n_spans; i++) {
        const struct ba_span *span = &prog->spans[i];
        for (uint32_t j = 0; j < span->n_ops; j++) {
            const struct ba_op *op = &prog->ops[span->op + j];
            if (t >= op->over)
                continue;
            s->until = LLONG_MAX;
            if (op->anim != anim) {
                anim = op->anim;
                k = anim_power(s, anim);
                anim_until = s->until;
            }
            run_op(s, op, k);
            until = sooner(until, s->until);
            if (sets_alpha(op->code))
                s->hidden_until = sooner(s->hidden_until, sooner(anim_until, s->until));
        }
        if ((span->n_cps || span->drawing.len) && !add_span(s, span, &last_effect))
            return false;
    }
    s->until = until;
    return desk->cells.n > 0;
}
