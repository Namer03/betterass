#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef BA_ICONV
#include <iconv.h>
#endif

#include "index.h"
#include "lib.h"
#include "sheet.h"
#include "sys.h"
#include "num.h"

enum {
    HDR_PLAYRESX = 1 << 0,
    HDR_PLAYRESY = 1 << 1,
    HDR_SCRIPTTYPE = 1 << 2,
    HDR_SCALEDBORDER = 1 << 3,
    HDR_OTHER = 1 << 4,
    HDR_FFMPEG = 1 << 5,
};

#define MAX_READORDER (10 * 1024 * 1024 * 8)

static const char ass_styles[] =
    "Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, "
    "BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, "
    "Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, "
    "Encoding";
static const char ssa_styles[] =
    "Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, TertiaryColour, "
    "BackColour, Bold, Italic, BorderStyle, Outline, Shadow, Alignment, MarginL, "
    "MarginR, MarginV, AlphaLevel, Encoding";
static const char ass_events[] =
    "Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text";
static const char ssa_events[] =
    "Marked, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text";

enum valkind { VAL_STR, VAL_NAME, VAL_COLOR, VAL_INT, VAL_NUM };

static const struct style_field {
    const char *name;
    uint16_t off;
    uint8_t kind;
    bool force_only;
} style_fields[] = {
    {"Name", offsetof(ASS_Style, Name), VAL_NAME},
    {"FontName", offsetof(ASS_Style, FontName), VAL_STR},
    {"PrimaryColour", offsetof(ASS_Style, PrimaryColour), VAL_COLOR},
    {"SecondaryColour", offsetof(ASS_Style, SecondaryColour), VAL_COLOR},
    {"OutlineColour", offsetof(ASS_Style, OutlineColour), VAL_COLOR},
    {"BackColour", offsetof(ASS_Style, BackColour), VAL_COLOR},
    {"FontSize", offsetof(ASS_Style, FontSize), VAL_NUM},
    {"Bold", offsetof(ASS_Style, Bold), VAL_INT},
    {"Italic", offsetof(ASS_Style, Italic), VAL_INT},
    {"Underline", offsetof(ASS_Style, Underline), VAL_INT},
    {"StrikeOut", offsetof(ASS_Style, StrikeOut), VAL_INT},
    {"Spacing", offsetof(ASS_Style, Spacing), VAL_NUM},
    {"Angle", offsetof(ASS_Style, Angle), VAL_NUM},
    {"BorderStyle", offsetof(ASS_Style, BorderStyle), VAL_INT},
    {"Alignment", offsetof(ASS_Style, Alignment), VAL_INT},
    {"MarginL", offsetof(ASS_Style, MarginL), VAL_INT},
    {"MarginR", offsetof(ASS_Style, MarginR), VAL_INT},
    {"MarginV", offsetof(ASS_Style, MarginV), VAL_INT},
    {"Encoding", offsetof(ASS_Style, Encoding), VAL_INT},
    {"ScaleX", offsetof(ASS_Style, ScaleX), VAL_NUM},
    {"ScaleY", offsetof(ASS_Style, ScaleY), VAL_NUM},
    {"Outline", offsetof(ASS_Style, Outline), VAL_NUM},
    {"Shadow", offsetof(ASS_Style, Shadow), VAL_NUM},
    {"Justify", offsetof(ASS_Style, Justify), VAL_INT, true},
    {"Blur", offsetof(ASS_Style, Blur), VAL_NUM, true},
};

enum event_field {
    EV_IGNORED, EV_LAYER, EV_STYLE, EV_NAME, EV_EFFECT, EV_MARGINL,
    EV_MARGINR, EV_MARGINV, EV_START, EV_END, EV_TEXT,
};

static const struct {
    const char *name;
    uint8_t id;
} event_fields[] = {
    {"Layer", EV_LAYER}, {"Style", EV_STYLE}, {"Name", EV_NAME},
    {"Actor", EV_NAME}, {"Effect", EV_EFFECT}, {"MarginL", EV_MARGINL},
    {"MarginR", EV_MARGINR}, {"MarginV", EV_MARGINV}, {"Start", EV_START},
    {"End", EV_END}, {"Duration", EV_END}, {"Text", EV_TEXT},
};

static void set_string(char **dst, const char *src)
{
    char *copy = strdup(src);
    if (copy) {
        free(*dst);
        *dst = copy;
    }
}

static int32_t header_int(const char *s)
{
    int base = 10;
    if (!ba_ncasecmp(s, "&h", 2) || !ba_ncasecmp(s, "0x", 2)) {
        s += 2;
        base = 16;
    }
    s = ba_skip_ws(s);
    bool neg = *s == '-';
    if (*s == '-' || *s == '+')
        s++;
    if (base == 16 && !ba_ncasecmp(s, "0x", 2))
        s += 2;

    uint32_t v = 0;
    for (;; s++) {
        int c = *s | 32;
        int digit = *s >= '0' && *s <= '9' ? *s - '0' :
                    c >= 'a' && c <= 'f' ? c - 'a' + 10 : 99;
        if (digit >= base)
            break;
        v = v * base + digit;
    }
    return neg ? 0u - v : v;
}

static uint32_t header_color(const char *s)
{
    uint32_t v = header_int(s);
    return v >> 24 | (v >> 8 & 0xff00) | (v & 0xff00) << 8 | v << 24;
}

static int header_bool(const char *s)
{
    s = ba_skip_ws(s);
    return !ba_ncasecmp(s, "yes", 3) || strtol(s, NULL, 10) > 0;
}

static ASS_YCbCrMatrix header_matrix(const char *s)
{
    static const struct {
        const char *name;
        ASS_YCbCrMatrix id;
    } known[] = {
        {"none", YCBCR_NONE},
        {"tv.601", YCBCR_BT601_TV}, {"pc.601", YCBCR_BT601_PC},
        {"tv.709", YCBCR_BT709_TV}, {"pc.709", YCBCR_BT709_PC},
        {"tv.240m", YCBCR_SMPTE240M_TV}, {"pc.240m", YCBCR_SMPTE240M_PC},
        {"tv.fcc", YCBCR_FCC_TV}, {"pc.fcc", YCBCR_FCC_PC},
    };
    s = ba_skip_ws(s);
    size_t len = strlen(s);
    if (!len)
        return YCBCR_DEFAULT;
    while (len && (s[len - 1] == ' ' || s[len - 1] == '\t'))
        len--;
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strlen(known[i].name) == len && !ba_ncasecmp(s, known[i].name, len))
            return known[i].id;
    }
    return YCBCR_UNKNOWN;
}

static long long timecode(const char *s)
{
    int v[4] = {0};
    const char *p = s;
    for (int i = 0; i < 4; i++) {
        int digits = 0;
        for (; *p >= '0' && *p <= '9' && digits < 9; p++, digits++)
            v[i] = v[i] * 10 + (*p - '0');
        if (!digits || (i < 3 && *p++ != ":: ."[i + (i == 2)])) {
            if (sscanf(s, "%d:%d:%d.%d", &v[0], &v[1], &v[2], &v[3]) < 4)
                return 0;
            break;
        }
    }
    return ((v[0] * 60LL + v[1]) * 60 + v[2]) * 1000 + v[3] * 10LL;
}

int ba_numpad_align(int v)
{
    if (v == INT_MIN)
        v = 2;
    else if (v < 0)
        v = -v;
    int h = (v - 1) % 3 + 1;
    return h | (v <= 3 ? VALIGN_SUB : v <= 6 ? VALIGN_CENTER : VALIGN_TOP);
}

static char *next_token(char **str, bool rtrim)
{
    char *start = (char *) ba_skip_ws(*str);
    if (!*start) {
        *str = start;
        return NULL;
    }
    char *end = start + strcspn(start, ",");
    *str = end + (*end == ',');
    while (rtrim && end > start && (end[-1] == ' ' || end[-1] == '\t'))
        end--;
    *end = 0;
    return start;
}

static void *grow_zeroed(void *arr, int n, int *max, size_t size)
{
    if (n < *max)
        return arr;
    if (*max >= INT_MAX / 2 - 1)
        return NULL;
    int want = *max * 2 + 1;
    void *grown = realloc(arr, want * size);
    if (grown)
        *max = want;
    return grown;
}

int ass_alloc_style(ASS_Track *track)
{
    ASS_Style *styles = grow_zeroed(track->styles, track->n_styles,
                                    &track->max_styles, sizeof(*styles));
    if (!styles)
        return -1;
    track->styles = styles;
    memset(&styles[track->n_styles], 0, sizeof(*styles));
    return track->n_styles++;
}

static void new_generation(ASS_Track *track)
{
    static uint64_t last;
    track->parser_priv->generation = __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED);
}

int ass_alloc_event(ASS_Track *track)
{
    ASS_Event *events = grow_zeroed(track->events, track->n_events,
                                    &track->max_events, sizeof(*events));
    if (!events)
        return -1;
    track->events = events;
    memset(&events[track->n_events], 0, sizeof(*events));
    return track->n_events++;
}

void ass_free_style(ASS_Track *track, int sid)
{
    free(track->styles[sid].Name);
    free(track->styles[sid].FontName);
}

void ass_nv_track_events_changed(ASS_Track *track)
{
    struct parser_priv *pp = track->parser_priv;
    pthread_mutex_lock(&pp->index_lock);
    pp->index.generation = 0;
    pp->motion.generation = 0;
    pthread_mutex_unlock(&pp->index_lock);
}

static void drop_event(ASS_Track *track, int eid)
{
    ASS_Event *event = &track->events[eid];
    free(event->Name);
    free(event->Effect);
    free(event->Text);
    if (ba_sheet_of(event))
        ba_sheet_drop(track, ba_sheet_of(event));
    free(event->render_priv);
}

void ass_free_event(ASS_Track *track, int eid)
{
    drop_event(track, eid);
    new_generation(track);
}

ASS_Track *ass_new_track(ASS_Library *lib)
{
    ASS_Track *track = calloc(1, sizeof(*track));
    if (!track)
        return NULL;
    track->library = lib;
    track->parser_priv = calloc(1, sizeof(*track->parser_priv));
    if (!track->parser_priv || ass_alloc_style(track) < 0)
        goto fail;

    ASS_Style *style = track->styles;
    *style = (ASS_Style) {
        .Name = strdup("Default"),
        .FontName = strdup("Arial"),
        .FontSize = 18,
        .PrimaryColour = 0xffffff00,
        .SecondaryColour = 0x00ffff00,
        .BackColour = 0x00000080,
        .Bold = 200,
        .ScaleX = 1,
        .ScaleY = 1,
        .BorderStyle = 1,
        .Outline = 2,
        .Shadow = 3,
        .Alignment = 2,
        .MarginL = 20,
        .MarginR = 20,
        .MarginV = 20,
    };
    if (!style->Name || !style->FontName)
        goto fail;
    new_generation(track);
    pthread_mutex_init(&track->parser_priv->index_lock, NULL);
    track->parser_priv->check_readorder = true;
    track->parser_priv->prune_delay = -1;
    track->parser_priv->prune_next = LLONG_MAX;
    return track;

fail:
    if (track->styles)
        ass_free_style(track, 0);
    free(track->styles);
    free(track->parser_priv);
    free(track);
    return NULL;
}

static void drop_embedded_font(struct parser_priv *pp)
{
    free(pp->font_name);
    free(pp->font_data);
    pp->font_name = pp->font_data = NULL;
    pp->font_len = pp->font_cap = 0;
}

void ass_free_track(ASS_Track *track)
{
    if (!track)
        return;
    ba_sheets_stop(track);
    ba_index_free(&track->parser_priv->index);
    ba_motion_free(&track->parser_priv->motion);
    pthread_mutex_destroy(&track->parser_priv->index_lock);
    for (int i = 0; i < track->n_styles; i++)
        ass_free_style(track, i);
    for (int i = 0; i < track->n_events; i++)
        ass_free_event(track, i);
    free(track->styles);
    free(track->events);
    free(track->style_format);
    free(track->event_format);
    free(track->Language);
    free(track->name);
    drop_embedded_font(track->parser_priv);
    free(track->parser_priv->seen);
    free(track->parser_priv->fields_src);
    free(track->parser_priv);
    free(track);
}

static int find_style(ASS_Track *track, const char *name)
{
    while (*name == '*')
        name++;
    if (!ba_casecmp(name, "Default"))
        name = "Default";
    for (int i = track->n_styles - 1; i >= 0; i--) {
        if (!strcmp(track->styles[i].Name, name))
            return i;
    }
    ba_msg(track->library, 2, "no style named '%s' found, using '%s'", name,
           track->styles[track->default_style].Name);
    return track->default_style;
}

static void load_event_fields(ASS_Track *track)
{
    struct parser_priv *pp = track->parser_priv;
    if (pp->fields_src && !strcmp(pp->fields_src, track->event_format))
        return;
    char *fmt = strdup(track->event_format), *q = fmt, *name;
    set_string(&pp->fields_src, track->event_format);
    pp->n_fields = 0;
    while (fmt && pp->n_fields < 32 && (name = next_token(&q, true))) {
        uint8_t id = EV_IGNORED;
        for (size_t i = 0; i < sizeof(event_fields) / sizeof(event_fields[0]); i++) {
            if (!ba_casecmp(name, event_fields[i].name))
                id = event_fields[i].id;
        }
        pp->fields[pp->n_fields++] = id;
    }
    free(fmt);
}

static bool parse_event(ASS_Track *track, ASS_Event *event, char *p, int skip)
{
    struct parser_priv *pp = track->parser_priv;
    load_event_fields(track);
    for (int i = skip; i < pp->n_fields; i++) {
        if (pp->fields[i] == EV_TEXT) {
            size_t len = strlen(p);
            while (len && strchr("\r\t ", p[len - 1]))
                len--;
            event->Text = ba_strndup(p, len);
            event->Duration -= event->Start;
            if (event->Text)
                ba_sheet_adopt(event);
            return event->Text;
        }
        char *token = next_token(&p, false);
        if (!token)
            return false;
        switch (pp->fields[i]) {
        case EV_LAYER:   event->Layer = header_int(token); break;
        case EV_STYLE:   event->Style = find_style(track, token); break;
        case EV_NAME:    set_string(&event->Name, token); break;
        case EV_EFFECT:  set_string(&event->Effect, token); break;
        case EV_MARGINL: event->MarginL = header_int(token); break;
        case EV_MARGINR: event->MarginR = header_int(token); break;
        case EV_MARGINV: event->MarginV = header_int(token); break;
        case EV_START:   event->Start = timecode(token); break;
        case EV_END:     event->Duration = timecode(token); break;
        }
    }
    return false;
}

static void set_alpha(ASS_Style *style, int32_t front, int32_t back)
{
    front = front < 0 ? 0 : front > 0xff ? 0xff : front;
    back = back < 0 ? 0 : back > 0xff ? 0xff : back;
    style->PrimaryColour = (style->PrimaryColour & ~0xffu) | front;
    style->SecondaryColour = (style->SecondaryColour & ~0xffu) | front;
    style->OutlineColour = (style->OutlineColour & ~0xffu) | front;
    style->BackColour = (style->BackColour & ~0xffu) | back;
}

static void set_style_field(ASS_Style *style, const char *name,
                            const char *value, bool forced)
{
    for (size_t i = 0; i < sizeof(style_fields) / sizeof(style_fields[0]); i++) {
        const struct style_field *f = &style_fields[i];
        if (ba_casecmp(name, f->name))
            continue;
        if (forced ? f->kind == VAL_NAME : f->force_only)
            return;
        void *dst = (char *) style + f->off;
        switch (f->kind) {
        case VAL_NAME:
            while (*value == '*')
                value++;
            set_string(dst, value);
            break;
        case VAL_STR:   set_string(dst, value); break;
        case VAL_COLOR: *(uint32_t *) dst = header_color(value); break;
        case VAL_INT:   *(int *) dst = header_int(value); break;
        case VAL_NUM:   *(double *) dst = ba_strtod(value, NULL); break;
        }
        return;
    }
}

static double non_negative(double v)
{
    return v > 0 ? v : 0;
}

static void parse_style(ASS_Track *track, char *p)
{
    bool ssa = track->track_type == TRACK_TYPE_SSA;
    if (!track->style_format)
        track->style_format = strdup(ssa ? ssa_styles : ass_styles);
    char *fmt = track->style_format ? strdup(track->style_format) : NULL;
    if (!fmt)
        return;
    int sid = ass_alloc_style(track);
    if (sid < 0) {
        free(fmt);
        return;
    }

    ASS_Style *style = &track->styles[sid];
    style->ScaleX = style->ScaleY = 100;
    int32_t alpha = 0;
    char *q = fmt, *name, *value;
    while ((name = next_token(&q, true)) && (value = next_token(&p, false))) {
        if (!ba_casecmp(name, "AlphaLevel")) {
            alpha = header_int(value);
            continue;
        }
        set_style_field(style, name, value, false);
        if (ssa && !ba_casecmp(name, "BackColour"))
            style->OutlineColour = style->BackColour;
        if (ba_casecmp(name, "Alignment"))
            continue;
        if (track->track_type == TRACK_TYPE_ASS)
            style->Alignment = ba_numpad_align(style->Alignment);
        else if (style->Alignment == 8)
            style->Alignment = 3;
        else if (style->Alignment == 4)
            style->Alignment = 11;
    }
    free(fmt);

    if (ssa)
        set_alpha(style, alpha, 0x80);
    style->ScaleX = non_negative(style->ScaleX) / 100;
    style->ScaleY = non_negative(style->ScaleY) / 100;
    style->Spacing = non_negative(style->Spacing);
    style->Outline = non_negative(style->Outline);
    style->Shadow = non_negative(style->Shadow);
    style->Bold = !!style->Bold;
    style->Italic = !!style->Italic;
    style->Underline = !!style->Underline;
    style->StrikeOut = !!style->StrikeOut;
    if (!style->Name || !*style->Name)
        set_string(&style->Name, "Default");
    if (!style->FontName)
        style->FontName = strdup("Arial");
    if (!style->Name || !style->FontName) {
        ass_free_style(track, sid);
        track->n_styles--;
        return;
    }
    if (!strcmp(style->Name, "Default"))
        track->default_style = sid;
}

static bool next_format_name(const char **p, const char **name, size_t *len)
{
    const char *s = ba_skip_ws(*p);
    if (!*s) {
        *p = s;
        return false;
    }
    size_t n = strcspn(s, ",");
    *p = s + n + (s[n] == ',');
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t'))
        n--;
    *name = n == 5 && !strncmp(s, "Actor", 5) ? "Name" : s;
    *len = *name == s ? n : 4;
    return true;
}

static bool same_format(const char *a, const char *b)
{
    const char *na, *nb;
    size_t la, lb;
    for (;;) {
        bool more_a = next_format_name(&a, &na, &la);
        bool more_b = next_format_name(&b, &nb, &lb);
        if (!more_a || !more_b)
            return more_a == more_b;
        if (la != lb || ba_ncasecmp(na, nb, la))
            return false;
    }
}

static void set_format(ASS_Track *track, char **slot, const char *fmt,
                       const char *ass, const char *ssa)
{
    set_string(slot, fmt);
    const char *std = track->track_type == TRACK_TYPE_ASS ? ass : ssa;
    if (!(track->parser_priv->headers & HDR_SCALEDBORDER) && !same_format(fmt, std))
        track->ScaledBorderAndShadow = 1;
}

static bool starts(const char *s, const char *prefix)
{
    return !strncmp(s, prefix, strlen(prefix));
}

static void styles_line(ASS_Track *track, char *s)
{
    if (starts(s, "Format:")) {
        set_format(track, &track->style_format, ba_skip_ws(s + 7),
                   ass_styles, ssa_styles);
    } else if (starts(s, "Style:")) {
        parse_style(track, (char *) ba_skip_ws(s + 6));
    }
}

static void script_type(ASS_Track *track, const char *s)
{
    size_t len = strlen(s);
    while (len && (s[len - 1] == ' ' || s[len - 1] == '\t'))
        len--;
    if (len < 4)
        return;
    bool plus = s[len - 1] == '+';
    len -= plus;
    if (len >= 4 && !strncmp(s + len - 4, "4.00", 4))
        track->track_type = plus ? TRACK_TYPE_ASS : TRACK_TYPE_SSA;
}

static void info_line(ASS_Track *track, char *s)
{
    unsigned hdr = HDR_OTHER;
    if (starts(s, "; Script generated by ")) {
        hdr = starts(s + 22, "FFmpeg/Lavc") ? HDR_FFMPEG : 0;
    } else if (starts(s, "PlayResX:")) {
        track->PlayResX = header_int(s + 9);
        hdr = HDR_PLAYRESX;
    } else if (starts(s, "PlayResY:")) {
        track->PlayResY = header_int(s + 9);
        hdr = HDR_PLAYRESY;
    } else if (starts(s, "LayoutResX:")) {
        track->LayoutResX = header_int(s + 11);
    } else if (starts(s, "LayoutResY:")) {
        track->LayoutResY = header_int(s + 11);
    } else if (starts(s, "Timer:")) {
        track->Timer = ba_strtod(s + 6, NULL);
    } else if (starts(s, "WrapStyle:")) {
        track->WrapStyle = header_int(s + 10);
    } else if (starts(s, "ScaledBorderAndShadow:")) {
        track->ScaledBorderAndShadow = header_bool(s + 22);
        hdr = HDR_SCALEDBORDER;
    } else if (starts(s, "Kerning:")) {
        track->Kerning = header_bool(s + 8);
    } else if (starts(s, "YCbCr Matrix:")) {
        track->YCbCrMatrix = header_matrix(s + 13);
    } else if (starts(s, "Language:")) {
        s += 9;
        s += strspn(s, " \t\n\v\f\r");
        free(track->Language);
        track->Language = ba_strndup(s, 2);
    } else if (starts(s, "ScriptType:")) {
        script_type(track, s + 11);
        hdr = HDR_SCRIPTTYPE;
    } else {
        hdr = 0;
    }
    track->parser_priv->headers |= hdr;
}

static void default_event_format(ASS_Track *track)
{
    track->parser_priv->section = SEC_EVENTS;
    track->event_format =
        strdup(track->track_type == TRACK_TYPE_SSA ? ssa_events : ass_events);
}

static void note_end(ASS_Track *track, const ASS_Event *event)
{
    long long end = event->Start + event->Duration;
    if (end < track->parser_priv->prune_next)
        track->parser_priv->prune_next = end;
}

static void events_line(ASS_Track *track, char *s)
{
    if (starts(s, "Format:")) {
        set_format(track, &track->event_format, ba_skip_ws(s + 7),
                   ass_events, ssa_events);
        bool ffmpeg_sub = track->parser_priv->headers ==
            (HDR_SCRIPTTYPE | HDR_PLAYRESX | HDR_PLAYRESY | HDR_FFMPEG);
        if (ffmpeg_sub && track->n_styles == 2 &&
            starts(track->styles[1].Name, "Default"))
            track->ScaledBorderAndShadow = 1;
    } else if (starts(s, "Dialogue:")) {
        if (!track->event_format)
            default_event_format(track);
        int eid = track->event_format ? ass_alloc_event(track) : -1;
        if (eid < 0)
            return;
        char *body = (char *) ba_skip_ws(s + 9);
        if (parse_event(track, &track->events[eid], body, 0)) {
            note_end(track, &track->events[eid]);
        } else {
            ass_free_event(track, eid);
            track->n_events--;
        }
    }
}

static void finish_font(ASS_Track *track)
{
    struct parser_priv *pp = track->parser_priv;
    size_t len = pp->font_len;
    uint8_t *out = len % 4 != 1 ? malloc(len / 4 * 3 + 3) : NULL;
    size_t n = 0;
    for (size_t i = 0; out && i < len; i += 4) {
        size_t have = len - i < 4 ? len - i : 4;
        uint32_t v = 0;
        for (size_t j = 0; j < have; j++)
            v |= (((uint8_t) pp->font_data[i + j] - 33u) & 63) << 6 * (3 - j);
        for (size_t j = 0; j + 1 < have; j++)
            out[n++] = v >> (16 - 8 * j);
    }
    if (n && track->library->extract_fonts)
        ass_add_font(track->library, pp->font_name, (char *) out, n);
    free(out);
    drop_embedded_font(pp);
}

static void fonts_line(ASS_Track *track, char *s)
{
    struct parser_priv *pp = track->parser_priv;
    if (starts(s, "fontname:")) {
        if (pp->font_name)
            finish_font(track);
        pp->font_name = strdup(ba_skip_ws(s + 9));
        return;
    }
    if (!pp->font_name)
        return;
    size_t len = strlen(s);
    if (pp->font_len + len > pp->font_cap) {
        size_t want = pp->font_cap * 2 + len + 65536;
        char *grown = realloc(pp->font_data, want);
        if (!grown) {
            drop_embedded_font(pp);
            return;
        }
        pp->font_data = grown;
        pp->font_cap = want;
    }
    memcpy(pp->font_data + pp->font_len, s, len);
    pp->font_len += len;
}

static void script_line(ASS_Track *track, char *s)
{
    struct parser_priv *pp = track->parser_priv;
    s = (char *) ba_skip_ws(s);
    if (*s == '[') {
        if (!ba_ncasecmp(s, "[Script Info]", 13)) {
            pp->section = SEC_INFO;
            return;
        } else if (!ba_ncasecmp(s, "[V4 Styles]", 11)) {
            pp->section = SEC_STYLES;
            track->track_type = TRACK_TYPE_SSA;
            return;
        } else if (!ba_ncasecmp(s, "[V4+ Styles]", 12)) {
            pp->section = SEC_STYLES;
            track->track_type = TRACK_TYPE_ASS;
            return;
        } else if (!ba_ncasecmp(s, "[Events]", 8)) {
            pp->section = SEC_EVENTS;
            return;
        } else if (!ba_ncasecmp(s, "[Fonts]", 7)) {
            pp->section = SEC_FONTS;
            return;
        }
    }
    switch (pp->section) {
    case SEC_INFO:   info_line(track, s); break;
    case SEC_STYLES: styles_line(track, s); break;
    case SEC_EVENTS: events_line(track, s); break;
    case SEC_FONTS:  fonts_line(track, s); break;
    case SEC_NONE:   break;
    }
}

static void parse_script(ASS_Track *track, char *p)
{
    for (;;) {
        for (;;) {
            if (*p == '\r' || *p == '\n')
                p++;
            else if (starts(p, "\xef\xbb\xbf"))
                p += 3;
            else
                break;
        }
        char *end = p + strcspn(p, "\r\n");
        if (end == p)
            break;
        bool last = !*end;
        *end = 0;
        script_line(track, p);
        if (last)
            break;
        p = end + 1;
    }
    if (track->parser_priv->font_name)
        finish_font(track);
}

static char *copy_text(const char *data, int size)
{
    char *s = malloc((size_t) size + 1);
    if (s) {
        memcpy(s, data, size);
        s[size] = 0;
    }
    return s;
}

void ass_process_data(ASS_Track *track, const char *data, int size)
{
    char *s = copy_text(data, size);
    if (s)
        parse_script(track, s);
    free(s);
}

void ass_process_codec_private(ASS_Track *track, const char *data, int size)
{
    ass_process_data(track, data, size);
    if (!track->event_format)
        default_event_format(track);
    ass_process_force_style(track);
}

static void force_header(ASS_Track *track, const char *name, const char *value)
{
    if (!ba_casecmp(name, "PlayResX"))
        track->PlayResX = header_int(value);
    else if (!ba_casecmp(name, "PlayResY"))
        track->PlayResY = header_int(value);
    else if (!ba_casecmp(name, "LayoutResX"))
        track->LayoutResX = header_int(value);
    else if (!ba_casecmp(name, "LayoutResY"))
        track->LayoutResY = header_int(value);
    else if (!ba_casecmp(name, "Timer"))
        track->Timer = ba_strtod(value, NULL);
    else if (!ba_casecmp(name, "WrapStyle"))
        track->WrapStyle = header_int(value);
    else if (!ba_casecmp(name, "ScaledBorderAndShadow"))
        track->ScaledBorderAndShadow = header_bool(value);
    else if (!ba_casecmp(name, "Kerning"))
        track->Kerning = header_bool(value);
    else if (!ba_casecmp(name, "YCbCr Matrix"))
        track->YCbCrMatrix = header_matrix(value);
}

void ass_process_force_style(ASS_Track *track)
{
    for (char **s = track->library->overrides; s && *s; s++) {
        const char *eq = strrchr(*s, '=');
        char *name = eq ? ba_strndup(*s, eq - *s) : NULL;
        if (!name)
            continue;
        const char *value = eq + 1;
        force_header(track, name, value);

        char *dot = strrchr(name, '.');
        const char *field = dot ? dot + 1 : name;
        if (dot)
            *dot = 0;
        for (int i = 0; i < track->n_styles; i++) {
            if (dot && ba_casecmp(track->styles[i].Name, name))
                continue;
            if (!ba_casecmp(field, "AlphaLevel")) {
                int32_t alpha = header_int(value);
                set_alpha(&track->styles[i], alpha, alpha);
            } else {
                set_style_field(&track->styles[i], field, value, true);
            }
        }
        free(name);
    }
}

void ass_set_check_readorder(ASS_Track *track, int check)
{
    track->parser_priv->check_readorder = check == 1;
}

static bool mark_seen(struct parser_priv *pp, int id)
{
    size_t word = id / 32;
    if (word >= pp->n_seen) {
        size_t want = word * 2 + 64;
        uint32_t *grown = realloc(pp->seen, want * 4);
        if (!grown)
            return false;
        memset(grown + pp->n_seen, 0, (want - pp->n_seen) * 4);
        pp->seen = grown;
        pp->n_seen = want;
    }
    uint32_t bit = 1u << id % 32;
    bool dup = pp->seen[word] & bit;
    pp->seen[word] |= bit;
    return dup;
}

void ba_unmark_seen(ASS_Track *track, int id)
{
    struct parser_priv *pp = track->parser_priv;
    if (id >= 0 && (size_t) id / 32 < pp->n_seen)
        pp->seen[id / 32] &= ~(1u << id % 32);
}

static bool readorder_in_range(int id)
{
    return id >= 0 && id < MAX_READORDER;
}

static bool duplicate_event(ASS_Track *track, int id)
{
    if (readorder_in_range(id))
        return mark_seen(track->parser_priv, id);
    for (int i = 0; i < track->n_events - 1; i++) {
        if (track->events[i].ReadOrder == id)
            return true;
    }
    return false;
}

void ass_process_chunk(ASS_Track *track, const char *data, int size,
                       long long start, long long duration)
{
    struct parser_priv *pp = track->parser_priv;
    if (!track->event_format) {
        ba_msg(track->library, 2, "Event format header missing");
        return;
    }
    if (pp->check_readorder && !pp->seen) {
        for (int i = 0; i < track->n_events; i++) {
            if (readorder_in_range(track->events[i].ReadOrder))
                mark_seen(pp, track->events[i].ReadOrder);
        }
    }

    char *s = copy_text(data, size), *p = s;
    int eid = s ? ass_alloc_event(track) : -1;
    if (eid < 0) {
        free(s);
        return;
    }

    ASS_Event *event = &track->events[eid];
    char *order = next_token(&p, false);
    char *layer = NULL;
    if (order) {
        event->ReadOrder = atoi(order);
        if (!pp->check_readorder || !duplicate_event(track, event->ReadOrder))
            layer = next_token(&p, false);
    }
    if (layer) {
        event->Layer = header_int(layer);
        if (parse_event(track, event, p, 3)) {
            event->Start = start;
            event->Duration = duration;
            note_end(track, event);
            free(s);
            return;
        }
    }
    drop_event(track, eid);
    track->n_events--;
    free(s);
}

void ass_flush_events(ASS_Track *track)
{
    ba_sheets_stop(track);
    for (int i = 0; i < track->n_events; i++)
        ass_free_event(track, i);
    track->n_events = 0;
    free(track->parser_priv->seen);
    track->parser_priv->seen = NULL;
    track->parser_priv->n_seen = 0;
}

void ass_configure_prune(ASS_Track *track, long long delay)
{
    track->parser_priv->prune_delay = delay;
}

void ass_prune_events(ASS_Track *track, long long deadline)
{
    struct parser_priv *pp = track->parser_priv;
    if (deadline < pp->prune_next)
        return;
    pp->prune_next = LLONG_MAX;
    int kept = 0;
    for (int i = 0; i < track->n_events; i++) {
        ASS_Event *event = &track->events[i];
        if (event->Start + event->Duration >= deadline) {
            note_end(track, event);
            track->events[kept++] = *event;
            continue;
        }
        ba_unmark_seen(track, event->ReadOrder);
        ass_free_event(track, i);
    }
    track->n_events = kept;
}

int ass_track_set_feature(ASS_Track *track, ASS_Feature feature, int enable)
{
    unsigned mask = 0;
    switch (feature) {
    case ASS_FEATURE_INCOMPATIBLE_EXTENSIONS:
        mask = ~0u;
        break;
    case ASS_FEATURE_BIDI_BRACKETS:
    case ASS_FEATURE_WHOLE_TEXT_LAYOUT:
    case ASS_FEATURE_WRAP_UNICODE:
        mask = 1u << feature;
        break;
    default:
        return -1;
    }
    if (enable)
        track->parser_priv->features |= mask;
    else
        track->parser_priv->features &= ~mask;
    return 0;
}

void ba_track_defaults(ASS_Track *track)
{
    int x = track->PlayResX, y = track->PlayResY;
    if (x > 0 && y > 0)
        return;
    if (x <= 0 && y <= 0) {
        x = 384;
        y = 288;
    } else if (y <= 0) {
        y = x == 1280 ? 1024 : (x - 1) - (x - 1) / 4;
        y = y < 1 ? 1 : y;
    } else {
        unsigned wide = y + y / 3u;
        x = y == 1024 ? 1280 : wide > INT_MAX ? INT_MAX : wide;
    }
    track->PlayResX = x;
    track->PlayResY = y;
}

long long ass_step_sub(ASS_Track *track, long long now, int movement)
{
    if (!track->n_events)
        return 0;
    int dir = (movement > 0) - (movement < 0);
    const ASS_Event *best = NULL;
    long long target = now;
    do {
        const ASS_Event *closest = NULL;
        long long closest_time = now;
        for (int i = 0; i < track->n_events; i++) {
            const ASS_Event *ev = &track->events[i];
            long long t = dir < 0 ? ev->Start + ev->Duration : ev->Start;
            if (dir > 0 ? t <= target : t >= target)
                continue;
            if (!closest || (dir > 0 ? t < closest_time :
                             dir < 0 ? t > closest_time : t >= closest_time)) {
                closest = ev;
                closest_time = t;
            }
        }
        target = closest_time + dir;
        movement -= dir;
        if (closest)
            best = closest;
    } while (movement);
    return best ? best->Start - now : 0;
}

static ASS_Track *read_script(ASS_Library *lib, char *text)
{
    ASS_Track *track = ass_new_track(lib);
    if (!track)
        return NULL;
    parse_script(track, text);
    for (int i = 0; i < track->n_events; i++)
        track->events[i].ReadOrder = i;
    if (track->track_type == TRACK_TYPE_UNKNOWN) {
        ass_free_track(track);
        return NULL;
    }
    ass_process_force_style(track);
    ba_index_of(track);
    track->parser_priv->index.checked = false;
    return track;
}

#ifdef BA_ICONV
static char *recode(ASS_Library *lib, char *data, size_t size, const char *codepage)
{
    iconv_t cd = iconv_open("UTF-8", codepage);
    if (cd == (iconv_t) -1) {
        ba_msg(lib, 1, "Cannot convert from codepage '%s'", codepage);
        return NULL;
    }
    size_t cap = size + 64, used = 0;
    char *out = malloc(cap);
    char *in = data;
    bool flushing = false;
    while (out) {
        char *dst = out + used;
        size_t room = cap - used - 1;
        size_t rc = iconv(cd, flushing ? NULL : &in, flushing ? NULL : &size,
                          &dst, &room);
        used = dst - out;
        if (rc != (size_t) -1) {
            if (flushing)
                break;
            flushing = true;
            continue;
        }
        char *grown = errno == E2BIG ? realloc(out, cap *= 2) : NULL;
        if (!grown)
            free(out);
        out = grown;
    }
    iconv_close(cd);
    if (out)
        out[used] = 0;
    return out;
}
#endif

static char *read_whole(ASS_Library *lib, const char *path, size_t *size)
{
    FILE *f = ba_fopen(path);
    if (!f) {
        ba_msg(lib, 2, "Cannot open '%s'", path);
        return NULL;
    }
    char *buf = NULL;
    long len = -1;
    if (!fseek(f, 0, SEEK_END))
        len = ftell(f);
    rewind(f);
    if (len > 0)
        buf = malloc((size_t) len + 1);
    if (buf && fread(buf, 1, len, f) != (size_t) len) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    if (buf) {
        buf[len] = 0;
        *size = len;
    }
    return buf;
}

static char *read_recoded(ASS_Library *lib, const char *path, const char *codepage)
{
    size_t size = 0;
    char *buf = read_whole(lib, path, &size);
#ifdef BA_ICONV
    if (buf && codepage) {
        char *utf8 = recode(lib, buf, size, codepage);
        free(buf);
        buf = utf8;
    }
#else
    (void) codepage;
#endif
    return buf;
}

ASS_Track *ass_read_memory(ASS_Library *lib, char *buf, size_t size,
                           const char *codepage)
{
    if (!buf)
        return NULL;
    char *text;
#ifdef BA_ICONV
    if (codepage)
        text = recode(lib, buf, size, codepage);
    else
#else
    (void) codepage;
#endif
    {
        text = malloc(size + 1);
        if (text) {
            memcpy(text, buf, size);
            text[size] = 0;
        }
    }
    ASS_Track *track = text ? read_script(lib, text) : NULL;
    free(text);
    return track;
}

ASS_Track *ass_read_file(ASS_Library *lib, const char *path, const char *codepage)
{
    char *text = read_recoded(lib, path, codepage);
    ASS_Track *track = text ? read_script(lib, text) : NULL;
    free(text);
    if (track)
        track->name = strdup(path);
    return track;
}

int ass_read_styles(ASS_Track *track, const char *path, const char *codepage)
{
    char *text = read_recoded(track->library, path, codepage);
    if (!text)
        return 1;
    enum ba_section old = track->parser_priv->section;
    track->parser_priv->section = SEC_STYLES;
    parse_script(track, text);
    track->parser_priv->section = old;
    free(text);
    return 0;
}
