#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ft2build.h>
#include FT_SFNT_NAMES_H
#include FT_TRUETYPE_IDS_H
#include FT_TRUETYPE_TABLES_H
#include FT_TYPE1_TABLES_H

#ifdef BA_FONTCONFIG
#include <fontconfig/fontconfig.h>
#include <fontconfig/fcfreetype.h>
#endif
#ifdef BA_ICONV
#include <iconv.h>
#endif

#include "font.h"
#include "sys.h"
#include "sysfont.h"

#define MAX_NAMES 100

struct names {
    char **v;
    int n;
};

struct entry {
    struct names families, fullnames;
    char *psname;
    int weight;
    bool bold, italic, postscript;
    char *path;
    int index;
    const struct ba_font_blob *blob;
    FT_Face probe;
    int uid;
    unsigned search;
#ifdef BA_FONTCONFIG
    FcPattern *pattern;
#endif
};

#define TV_FILES (25 * 3 * 2)

// A font file kept open to look for characters in.
struct probe {
    FT_Face face;
    bool tried;
};

struct ba_fonts {
    pthread_mutex_t lock;
    ASS_Library *lib;
    FT_Library ft;
    char *default_family, *default_path;
    struct entry *entries;
    int n_entries, cap_entries;
    int n_blobs;
    struct ba_font **fonts;
    int n_fonts;
    hb_font_funcs_t *funcs;
    struct ba_sysfont *sys;
    struct names searched;
    unsigned search;
    uint32_t nowhere[64];       // characters that no font of the TV has
    unsigned n_nowhere;
    struct probe default_probe, tv[TV_FILES];
#ifdef BA_FONTCONFIG
    FcConfig *fc;
    pthread_t sorter;
    bool has_sorter;
    FcFontSet *fallbacks;
    FcCharSet *fallback_chars;
#endif
};

static bool names_add(struct names *l, const char *name)
{
    if (l->n >= MAX_NAMES)
        return true;
    char **grown = realloc(l->v, (l->n + 1) * sizeof(char *));
    if (!grown)
        return false;
    l->v = grown;
    l->v[l->n] = strdup(name);
    return l->v[l->n++];
}

static void names_free(struct names *l)
{
    for (int i = 0; i < l->n; i++)
        free(l->v[i]);
    free(l->v);
}

static bool names_have(const struct names *l, const char *name)
{
    for (int i = 0; i < l->n; i++) {
        if (!ba_casecmp(l->v[i], name))
            return true;
    }
    return false;
}

static struct entry *new_entry(struct ba_fonts *f)
{
    if (f->n_entries == f->cap_entries) {
        int cap = f->cap_entries * 2 + 64;
        struct entry *grown = realloc(f->entries, cap * sizeof(*grown));
        if (!grown)
            return NULL;
        f->entries = grown;
        f->cap_entries = cap;
    }
    struct entry *e = &f->entries[f->n_entries++];
    *e = (struct entry) {.uid = f->n_entries};
    return e;
}

static TT_OS2 *os2_table(FT_Face face)
{
    return FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
}

static int face_weight(FT_Face face)
{
    static const short legacy[] = {0, 100, 200, 300, 350, 400, 600, 700, 800, 900};
    TT_OS2 *os2 = os2_table(face);
    int w = os2 ? os2->usWeightClass : 0;
    if (!w)
        return face->style_flags & FT_STYLE_FLAG_BOLD ? 700 : 400;
    return w < 10 ? legacy[w] : w;
}

static bool face_bold(FT_Face face)
{
    TT_OS2 *os2 = os2_table(face);
    return os2 ? os2->fsSelection & 1 << 5 : face->style_flags & FT_STYLE_FLAG_BOLD;
}

static bool face_italic(FT_Face face)
{
    TT_OS2 *os2 = os2_table(face);
    return os2 ? os2->fsSelection & 1 : face->style_flags & FT_STYLE_FLAG_ITALIC;
}

static bool face_postscript(FT_Face face)
{
    PS_FontInfoRec info;
    return !FT_Get_PS_Font_Info(face, &info);
}

static void pick_charmap(FT_Face face)
{
    FT_CharMap ms = NULL, unicode = NULL;
    for (int i = 0; i < face->num_charmaps; i++) {
        FT_CharMap cm = face->charmaps[i];
        if (cm->platform_id != TT_PLATFORM_MICROSOFT)
            continue;
        if (cm->encoding_id == TT_MS_ID_UCS_4) {
            FT_Set_Charmap(face, cm);
            return;
        }
        if (cm->encoding_id == TT_MS_ID_UNICODE_CS && !unicode)
            unicode = cm;
        if (!ms)
            ms = cm;
    }
    if (unicode)
        ms = unicode;
    if (ms)
        FT_Set_Charmap(face, ms);
    else if (!face->charmap && face->num_charmaps)
        FT_Set_Charmap(face, face->charmaps[0]);
}

static uint32_t to_symbol(FT_Face face, uint32_t cp)
{
    FT_UInt gid;
    FT_ULong first = FT_Get_First_Char(face, &gid);
    uint32_t off;
    switch (first & 0xff00) {
    case 0xf000: off = 0xf000; break;
    case 0xe000:
    case 0x0000: off = 0; break;
    default:     off = first - 0x20;
    }
    TT_OS2 *os2 = os2_table(face);
    bool pictorial = os2 && os2->panose[0] == 5 && !(os2->fsSelection & 0xff);
    if (!off && !pictorial)
        return cp;
    if (cp <= 0xff)
        return off + cp;
    if (cp >= 0xf020 && cp <= 0xf0ff)
        return off + (cp & 0xff);
    return 0;
}

static uint32_t to_codepage(int encoding, uint32_t cp)
{
#ifdef BA_ICONV
    const char *name = NULL;
    switch (encoding) {
    case TT_MS_ID_SJIS:    name = "CP932"; break;
    case TT_MS_ID_GB2312:  name = "CP936"; break;
    case TT_MS_ID_BIG_5:   name = "CP950"; break;
    case TT_MS_ID_WANSUNG: name = "CP949"; break;
    case TT_MS_ID_JOHAB:   name = "CP1361"; break;
    }
    iconv_t cd = name ? iconv_open(name, "UTF-32LE") : (iconv_t) -1;
    if (cd == (iconv_t) -1)
        return 0;
    char in[4] = {cp, cp >> 8, cp >> 16, cp >> 24}, out[2];
    char *src = in, *dst = out;
    size_t left = 4, room = 2;
    size_t rc = iconv(cd, &src, &left, &dst, &room);
    iconv_close(cd);
    if (rc)
        return 0;
    return room ? (uint8_t) out[0] : (uint8_t) out[0] << 8 | (uint8_t) out[1];
#else
    (void) encoding;
    (void) cp;
    return 0;
#endif
}

static int char_index(FT_Face face, uint32_t cp)
{
    FT_CharMap cm = face->charmap;
    if (cm && cm->platform_id == TT_PLATFORM_MICROSOFT) {
        switch (cm->encoding_id) {
        case TT_MS_ID_SYMBOL_CS:
            cp = to_symbol(face, cp);
            break;
        case TT_MS_ID_SJIS:
        case TT_MS_ID_GB2312:
        case TT_MS_ID_BIG_5:
        case TT_MS_ID_WANSUNG:
        case TT_MS_ID_JOHAB:
            cp = to_codepage(cm->encoding_id, cp);
            break;
        }
    }
    return cp ? FT_Get_Char_Index(face, cp) : 0;
}

static void utf16_name(char *dst, size_t room, const uint8_t *s, size_t len)
{
    char *end = dst + room - 5;
    for (size_t i = 0; i + 1 < len && dst < end; i += 2) {
        uint32_t c = s[i] << 8 | s[i + 1];
        if (c >= 0xd800 && c < 0xdc00 && i + 3 < len) {
            uint32_t lo = s[i + 2] << 8 | s[i + 3];
            i += 2;
            c = lo >= 0xdc00 && lo < 0xe000 ?
                0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00) : 0xfffd;
        } else if (c >= 0xd800 && c < 0xe000) {
            c = 0xfffd;
        }
        if (c < 0x80) {
            *dst++ = c;
        } else if (c < 0x800) {
            *dst++ = c >> 6 | 0xc0;
            *dst++ = (c & 0x3f) | 0x80;
        } else if (c < 0x10000) {
            *dst++ = c >> 12 | 0xe0;
            *dst++ = (c >> 6 & 0x3f) | 0x80;
            *dst++ = (c & 0x3f) | 0x80;
        } else {
            *dst++ = c >> 18 | 0xf0;
            *dst++ = (c >> 12 & 0x3f) | 0x80;
            *dst++ = (c >> 6 & 0x3f) | 0x80;
            *dst++ = (c & 0x3f) | 0x80;
        }
    }
    *dst = 0;
}

static bool describe_face(struct entry *e, FT_Face face)
{
    if (!FT_IS_SCALABLE(face))
        return false;
    int n = FT_Get_Sfnt_Name_Count(face);
    for (int i = 0; i < n; i++) {
        FT_SfntName name;
        if (FT_Get_Sfnt_Name(face, i, &name) || name.platform_id != TT_PLATFORM_MICROSOFT)
            continue;
        if (name.name_id != TT_NAME_ID_FULL_NAME && name.name_id != TT_NAME_ID_FONT_FAMILY)
            continue;
        char buf[1024];
        utf16_name(buf, sizeof(buf), name.string, name.string_len);
        names_add(name.name_id == TT_NAME_ID_FULL_NAME ? &e->fullnames : &e->families, buf);
    }
    if (!e->families.n && face->family_name)
        names_add(&e->families, face->family_name);
    if (!e->families.n)
        return false;
    const char *ps = FT_Get_Postscript_Name(face);
    e->psname = ps ? strdup(ps) : NULL;
    e->weight = face_weight(face);
    e->bold = face_bold(face);
    e->italic = face_italic(face);
    e->postscript = face_postscript(face);
    return true;
}

static void free_entry(struct entry *e)
{
    names_free(&e->families);
    names_free(&e->fullnames);
    free(e->psname);
    free(e->path);
    if (e->probe)
        FT_Done_Face(e->probe);
#ifdef BA_FONTCONFIG
    if (e->pattern)
        FcPatternDestroy(e->pattern);
#endif
}

static void add_blob(struct ba_fonts *f, int idx)
{
    const struct ba_font_blob *blob = &f->lib->fonts[idx];
    int n_faces = 1;
    for (int i = 0; i < n_faces; i++) {
        FT_Face face;
        if (FT_New_Memory_Face(f->ft, (uint8_t *) blob->data, blob->size, i, &face)) {
            ba_msg(f->lib, 2, "Error opening memory font '%s'", blob->name);
            continue;
        }
        n_faces = face->num_faces;
        pick_charmap(face);
        struct entry *e = new_entry(f);
        if (!e) {
            FT_Done_Face(face);
            return;
        }
        e->probe = face;
        e->blob = blob;
        e->index = i;
        if (!describe_face(e, face)) {
            free_entry(e);
            f->n_entries--;
        }
    }
}

void ba_fonts_update(struct ba_fonts *f)
{
    for (; f->n_blobs < f->lib->n_fonts; f->n_blobs++)
        add_blob(f, f->n_blobs);
}

static void load_file(void *ctx, const char *name)
{
    ASS_Library *lib = ctx;
    char path[4096];
    if (name[0] == '.' ||
        snprintf(path, sizeof(path), "%s/%s", lib->fonts_dir, name) >= (int) sizeof(path))
        return;
    FILE *file = ba_fopen(path);
    if (!file)
        return;
    long size = fseek(file, 0, SEEK_END) ? -1 : ftell(file);
    rewind(file);
    char *data = size > 0 && size < INT_MAX ? malloc(size) : NULL;
    if (data && fread(data, 1, size, file) == (size_t) size)
        ass_add_font(lib, name, data, size);
    free(data);
    fclose(file);
}

#ifdef _WIN32
static unsigned long read_font(FT_Stream s, unsigned long at, unsigned char *buf,
                               unsigned long n)
{
    FILE *file = s->descriptor.pointer;
    if (fseek(file, at, SEEK_SET))
        return n ? 0 : 1;
    return n ? fread(buf, 1, n, file) : 0;
}

static void close_font(FT_Stream s)
{
    fclose(s->descriptor.pointer);
    free(s);
}

static FT_Error open_face(FT_Library ft, const char *path, int index, FT_Face *face)
{
    FT_Stream s = calloc(1, sizeof(*s));
    FILE *file = s ? ba_fopen(path) : NULL;
    if (!file) {
        free(s);
        return FT_Err_Cannot_Open_Resource;
    }
    fseek(file, 0, SEEK_END);
    s->size = ftell(file);
    s->descriptor.pointer = file;
    s->read = read_font;
    s->close = close_font;
    FT_Open_Args args = {.flags = FT_OPEN_STREAM, .stream = s};
    return FT_Open_Face(ft, &args, index, face);
}
#else
static FT_Error open_face(FT_Library ft, const char *path, int index, FT_Face *face)
{
    return FT_New_Face(ft, path, index, face);
}
#endif

static bool open_named(FT_Library ft, const char *path, const char *psname, FT_Face *face)
{
    int n = 1;
    for (int i = 0; i < n; i++) {
        if (open_face(ft, path, i, face))
            return false;
        n = (*face)->num_faces;
        const char *ps = FT_Get_Postscript_Name(*face);
        if (n == 1 || (ps && !strcmp(ps, psname)))
            return true;
        FT_Done_Face(*face);
    }
    return false;
}

struct wanted {
    struct ba_fonts *fonts;
    const char *name;
};

static void add_file(void *ctx, const char *path, int index, const char *psname)
{
    struct wanted *want = ctx;
    struct ba_fonts *f = want->fonts;
    struct entry *e = NULL;
    for (int i = 0; i < f->n_entries && !e; i++) {
        struct entry *old = &f->entries[i];
        if (old->path && !strcmp(old->path, path) &&
            (psname ? old->psname && !strcmp(old->psname, psname) : old->index == index))
            e = old;
    }
    if (!e) {
        FT_Face face;
        if (psname ? !open_named(f->ft, path, psname, &face) :
                     open_face(f->ft, path, index, &face))
            return;
        pick_charmap(face);
        e = new_entry(f);
        if (!e) {
            FT_Done_Face(face);
            return;
        }
        e->probe = face;
        e->path = strdup(path);
        e->index = face->face_index;
        if (!e->path || !describe_face(e, face)) {
            free_entry(e);
            f->n_entries--;
            return;
        }
    }
    e->search = f->search;
    if (want->name && !names_have(&e->families, want->name) &&
        !names_have(&e->fullnames, want->name) &&
        (!e->psname || ba_casecmp(e->psname, want->name)))
        names_add(&e->families, want->name);
}

static void search_system(struct ba_fonts *f, const char *name)
{
    if (!f->sys || names_have(&f->searched, name))
        return;
    names_add(&f->searched, name);
    f->search++;
    ba_sysfont_find(f->sys, name, add_file, &(struct wanted) {f, name});
}

#ifdef BA_FONTCONFIG
static void fc_names(FcPattern *pat, const char *key, struct names *out)
{
    FcChar8 *s;
    for (int i = 0; FcPatternGetString(pat, key, i, &s) == FcResultMatch; i++)
        names_add(out, (char *) s);
}

static void fc_defaults(struct ba_fonts *f, FcPattern *pat)
{
#if FC_VERSION >= 21700
    FcConfigSetDefaultSubstitute(f->fc, pat);
#else
    (void) f;
    FcDefaultSubstitute(pat);
#endif
}

static bool fc_postscript(FcPattern *pat)
{
    FcChar8 *s;
    if (FcPatternGetString(pat, FC_FONTFORMAT, 0, &s) != FcResultMatch)
        return false;
    const char *fmt = (char *) s;
    return !strcmp(fmt, "Type 1") || !strcmp(fmt, "Type 42") ||
           !strcmp(fmt, "CID Type 1") || !strcmp(fmt, "CFF");
}

static void fc_scan(struct ba_fonts *f, const char *config)
{
    f->fc = FcConfigCreate();
    if (!f->fc || !FcConfigParseAndLoad(f->fc, (FcChar8 *) config, FcTrue)) {
        if (f->fc)
            FcConfigDestroy(f->fc);
        f->fc = FcInitLoadConfig();
    }
    if (f->fc && !FcConfigBuildFonts(f->fc)) {
        FcConfigDestroy(f->fc);
        f->fc = NULL;
    }
    if (!f->fc) {
        ba_msg(f->lib, 1, "No valid fontconfig configuration found");
        return;
    }

    FcPattern *any = FcPatternCreate();
    fc_defaults(f, any);
    FcResult res;
    FcFontSet *set = FcFontSort(f->fc, any, FcFalse, NULL, &res);
    FcPatternDestroy(any);
    for (int i = 0; set && i < set->nfont; i++) {
        FcPattern *pat = set->fonts[i];
        FcBool outline;
        int slant, index;
        double weight;
        FcChar8 *path, *ps;
        if (FcPatternGetBool(pat, FC_OUTLINE, 0, &outline) || !outline ||
            FcPatternGetInteger(pat, FC_SLANT, 0, &slant) ||
            FcPatternGetDouble(pat, FC_WEIGHT, 0, &weight) ||
            FcPatternGetInteger(pat, FC_INDEX, 0, &index) ||
            FcPatternGetString(pat, FC_FILE, 0, &path))
            continue;
        struct entry *e = new_entry(f);
        if (!e)
            break;
#if FC_VERSION >= 21292
        e->weight = FcWeightToOpenTypeDouble(weight) + 0.5;
#else
        e->weight = FcWeightToOpenType(weight + 0.5) + 0.5;
#endif
        e->italic = slant >= FC_SLANT_ITALIC;
        e->index = index;
        e->path = strdup((char *) path);
        fc_names(pat, FC_FAMILY, &e->families);
        fc_names(pat, FC_FULLNAME, &e->fullnames);
        if (FcPatternGetString(pat, FC_POSTSCRIPT_NAME, 0, &ps) == FcResultMatch)
            e->psname = strdup((char *) ps);
        e->postscript = fc_postscript(pat);
        FcPatternReference(pat);
        e->pattern = pat;
    }
    if (set)
        FcFontSetDestroy(set);
}

static void fc_substitutes(struct ba_fonts *f, const char *name, struct names *out)
{
    static const char mark[] = "__betterass_end";
    FcPattern *pat = FcPatternCreate();
    FcPatternAddString(pat, FC_FAMILY, (FcChar8 *) name);
    FcPatternAddString(pat, FC_FAMILY, (FcChar8 *) mark);
    FcPatternAddBool(pat, FC_OUTLINE, FcTrue);
    if (FcConfigSubstitute(f->fc, pat, FcMatchPattern)) {
        FcChar8 *s;
        for (int i = 0; FcPatternGetString(pat, FC_FAMILY, i, &s) == FcResultMatch; i++) {
            if (!strcmp((char *) s, mark))
                break;
            names_add(out, (char *) s);
        }
    }
    FcPatternDestroy(pat);
}

static void *sort_fallbacks(void *arg)
{
    struct ba_fonts *f = arg;
    FcPattern *pat = FcPatternCreate();
    FcPatternAddString(pat, FC_FAMILY, (FcChar8 *) "sans-serif");
    FcPatternAddBool(pat, FC_OUTLINE, FcTrue);
    FcConfigSubstitute(f->fc, pat, FcMatchPattern);
    fc_defaults(f, pat);
    FcPatternDel(pat, FC_LANG);
    FcResult res;
    f->fallbacks = FcFontSort(f->fc, pat, FcTrue, &f->fallback_chars, &res);
    if (!f->fallbacks)
        f->fallbacks = FcFontSetCreate();
    FcPatternDestroy(pat);
    return NULL;
}

static void wait_for_fallbacks(struct ba_fonts *f)
{
    if (f->has_sorter)
        pthread_join(f->sorter, NULL);
    f->has_sorter = false;
}

static const char *fc_fallback(struct ba_fonts *f, uint32_t cp)
{
    wait_for_fallbacks(f);
    if (!f->fallbacks)
        sort_fallbacks(f);
    if (cp && (!f->fallback_chars || !FcCharSetHasChar(f->fallback_chars, cp)))
        return NULL;
    for (int i = 0; i < f->fallbacks->nfont; i++) {
        FcPattern *pat = f->fallbacks->fonts[i];
        FcCharSet *chars;
        FcChar8 *family;
        if (cp && (FcPatternGetCharSet(pat, FC_CHARSET, 0, &chars) ||
                   !FcCharSetHasChar(chars, cp)))
            continue;
        if (FcPatternGetString(pat, FC_FAMILY, 0, &family) == FcResultMatch)
            return (char *) family;
        return NULL;
    }
    return NULL;
}
#endif

static bool entry_covers(const struct entry *e, uint32_t cp)
{
    if (!cp)
        return true;
#ifdef BA_FONTCONFIG
    if (e->pattern) {
        FcCharSet *chars;
        return FcPatternGetCharSet(e->pattern, FC_CHARSET, 0, &chars) == FcResultMatch &&
               FcCharSetHasChar(chars, cp);
    }
#endif
    return e->probe && char_index(e->probe, cp);
}

static bool full_name_match(const struct entry *e, const char *name)
{
    bool full = names_have(&e->fullnames, name);
    bool ps = e->psname && !ba_casecmp(e->psname, name);
    return full == ps ? full : e->postscript ? ps : full;
}

static unsigned style_distance(const struct entry *e, unsigned bold, unsigned italic)
{
    unsigned score = italic && !e->italic ? 1 : !italic && e->italic ? 4 : 0;
    int weight = e->weight;
    if ((int) bold > e->weight + 150 && !e->bold)
        weight += 120;
    return score + 73 * abs(weight - (int) bold) / 256;
}

static struct entry *match_name(struct ba_fonts *f, const char *name,
                                unsigned bold, unsigned italic, uint32_t cp)
{
    struct entry *best = NULL;
    unsigned best_score = UINT_MAX;
    for (int i = 0; i < f->n_entries && best_score; i++) {
        struct entry *e = &f->entries[i];
        unsigned score = UINT_MAX;
        if (names_have(&e->families, name))
            score = style_distance(e, bold, italic);
        else if (full_name_match(e, name))
            score = 0;
        if (score < best_score && entry_covers(e, cp)) {
            best = e;
            best_score = score;
        }
        if (!score)
            break;
    }
    return best;
}

static struct entry *system_fallback(struct ba_fonts *f, const char *family,
                                     unsigned bold, unsigned italic, uint32_t cp)
{
    if (!f->sys)
        return NULL;
    f->search++;
    ba_sysfont_fallback(f->sys, family, cp ? cp : 'a', bold, italic, add_file,
                        &(struct wanted) {f, NULL});
    struct entry *best = NULL;
    for (int i = 0; i < f->n_entries; i++) {
        struct entry *e = &f->entries[i];
        if (e->search == f->search && entry_covers(e, cp) &&
            (!best || style_distance(e, bold, italic) < style_distance(best, bold, italic)))
            best = e;
    }
    return best;
}

static struct entry *match_family(struct ba_fonts *f, const char *family,
                                  unsigned bold, unsigned italic, uint32_t cp)
{
    struct names subs = {0};
#ifdef BA_FONTCONFIG
    if (f->fc)
        fc_substitutes(f, family, &subs);
#endif
    if (!subs.n) {
        const char *alias = f->sys ? ba_sysfont_alias(family) : NULL;
        names_add(&subs, alias ? alias : family);
    }
    struct entry *e = NULL;
    for (int i = 0; i < subs.n && !e; i++) {
        search_system(f, subs.v[i]);
        e = match_name(f, subs.v[i], bold, italic, cp);
    }
    names_free(&subs);
    return e;
}

#ifndef _WIN32
static bool file_covers(struct ba_fonts *f, struct probe *p, const char *path, uint32_t cp)
{
    if (!p->tried) {
        p->tried = true;
        if (open_face(f->ft, path, 0, &p->face))
            p->face = NULL;
        else
            pick_charmap(p->face);
    }
    return p->face && char_index(p->face, cp);
}

// A Samsung TV has no font provider, but fonts for most scripts, always in the same place.
// Elsewhere there are no such files. For a character that neither the file's own fonts
// nor the default font have; what was found once is kept.
static struct entry *tv_font(struct ba_fonts *f, unsigned bold, uint32_t cp)
{
    static const char dir[] = "/usr/share/fonts/";
    static const char *const names[] = {
        "SamsungOneUI", "SamsungOneUIJP", "SamsungOneUIKorean", "SamsungOneUISCN",
        "SamsungOneUITCN", "SamsungOneFallbackVD", "SamsungOneUIArabic",
        "SamsungOneUIHebrew", "SamsungOneUIThai", "SamsungOneUIDevanagari",
        "SamsungOneUIArmenian", "SamsungOneUIGeorgian", "SamsungOneUIBangla",
        "SamsungOneUIGujarati", "SamsungOneUIGurmukhi", "SamsungOneUIKannada",
        "SamsungOneUIKhmer", "SamsungOneUILao", "SamsungOneUIMalayalam",
        "SamsungOneUIMyanmar", "SamsungOneUIOdia", "SamsungOneUISinhala",
        "SamsungOneUITamil", "SamsungOneUITelugu", "SamsungOneUIEthiopic",
    };
    static const char *const weights[2][3] = {{"400", "450", "300"}, {"600", "700", "400"}};
    if (!cp || (f->default_path && file_covers(f, &f->default_probe, f->default_path, cp)))
        return NULL;
    unsigned kept = f->n_nowhere < 64 ? f->n_nowhere : 64;
    for (unsigned i = 0; i < kept; i++) {
        if (f->nowhere[i] == cp)
            return NULL;
    }
    char path[128];
    _Static_assert(sizeof(names) / sizeof(names[0]) * 6 == TV_FILES, "a place for each file");
    for (unsigned n = 0; n < TV_FILES / 2; n++) {
        snprintf(path, sizeof(path), "%s%s-%s.ttf", dir, names[n / 3],
                 weights[bold >= 600][n % 3]);
        if (!file_covers(f, &f->tv[n + (bold >= 600 ? TV_FILES / 2 : 0)], path, cp))
            continue;
        f->search++;
        add_file(&(struct wanted) {f, NULL}, path, 0, NULL);
        for (int i = 0; i < f->n_entries; i++) {
            struct entry *e = &f->entries[i];
            if (e->path && !strcmp(e->path, path)) {
                ba_msg(f->lib, 4, "Glyph 0x%X from the TV's %s", cp, path);
                return e;
            }
        }
    }
    f->nowhere[f->n_nowhere++ % 64] = cp;
    return NULL;
}
#endif

static struct entry *select_entry(struct ba_fonts *f, const struct ba_font *font, uint32_t cp)
{
    struct entry *e = NULL;
    if (*font->family)
        e = match_family(f, font->family, font->bold, font->italic, cp);
    if (!e && f->default_family)
        e = match_family(f, f->default_family, font->bold, font->italic, cp);
#ifdef BA_FONTCONFIG
    if (!e && f->fc) {
        const char *family = fc_fallback(f, cp);
        if (family)
            e = match_family(f, family, font->bold, font->italic, cp);
    }
#endif
    if (!e)
        e = system_fallback(f, *font->family ? font->family : "sans-serif",
                            font->bold, font->italic, cp);
#ifndef _WIN32
    if (!e)
        e = tv_font(f, font->bold, cp);
#endif
    return e;
}

static void fix_metrics(FT_Face face)
{
    TT_OS2 *os2 = os2_table(face);
    if (os2 && (short) os2->usWinAscent + (short) os2->usWinDescent != 0) {
        face->ascender = (short) os2->usWinAscent;
        face->descender = -(short) os2->usWinDescent;
        face->height = face->ascender - face->descender;
    }
    if (face->ascender - face->descender && face->height)
        return;
    if (os2 && os2->sTypoAscender - os2->sTypoDescender) {
        face->ascender = os2->sTypoAscender;
        face->descender = os2->sTypoDescender;
    } else {
        face->ascender = face->bbox.yMax;
        face->descender = face->bbox.yMin;
    }
    face->height = face->ascender - face->descender;
}

static hb_blob_t *load_table(hb_face_t *hb, hb_tag_t tag, void *data)
{
    (void) hb;
    FT_ULong len = 0;
    if (FT_Load_Sfnt_Table(data, tag, 0, NULL, &len))
        return NULL;
    char *buf = malloc(len);
    if (!buf || FT_Load_Sfnt_Table(data, tag, 0, (FT_Byte *) buf, &len)) {
        free(buf);
        return NULL;
    }
    return hb_blob_create(buf, len, HB_MEMORY_MODE_WRITABLE, buf, free);
}

static int add_face(struct ba_fonts *f, struct ba_font *font, uint32_t cp)
{
    if (font->n_faces == BA_MAX_FACES)
        return -1;
    const struct entry *e = select_entry(f, font, cp);
    if (!e && !f->default_path) {
        ba_msg(f->lib, 2, "No font found for '%s' with glyph 0x%X", font->family, cp);
        return -1;
    }
    int uid = e ? e->uid : 0;
    for (int i = 0; i < font->n_faces; i++) {
        if (font->faces[i]->uid == uid)
            return i;
    }

    FT_Face ft;
    int err = e && e->blob ?
        FT_New_Memory_Face(f->ft, (uint8_t *) e->blob->data, e->blob->size, e->index, &ft) :
        open_face(f->ft, e ? e->path : f->default_path, e ? e->index : 0, &ft);
    struct ba_face *face = err ? NULL : calloc(1, sizeof(*face));
    if (!face) {
        if (!err)
            FT_Done_Face(ft);
        return -1;
    }
    pick_charmap(ft);
    fix_metrics(ft);
    pthread_mutex_init(&face->lock, NULL);
    face->ft = ft;
    face->uid = uid;
    face->vertical = font->vertical;
    face->fake_italic = !face_italic(ft) && font->italic > 55;
    face->fake_bold = !face_bold(ft) && (int) font->bold > face_weight(ft) + 150;

    hb_face_t *hb = hb_face_create_for_tables(load_table, ft, NULL);
    hb_face_set_index(hb, ft->face_index);
    hb_face_set_upem(hb, ft->units_per_EM);
    face->hb = hb_font_create(hb);
    hb_face_destroy(hb);
    font->faces[font->n_faces] = face;
    return font->n_faces++;
}

struct ba_font *ba_font_get(struct ba_fonts *f, const char *family, size_t len,
                            unsigned bold, unsigned italic)
{
    bool vertical = len && *family == '@';
    family += vertical;
    len -= vertical;
    for (int i = 0; i < f->n_fonts; i++) {
        struct ba_font *font = f->fonts[i];
        if (font->bold == bold && font->italic == italic && font->vertical == vertical &&
            !strncmp(font->family, family, len) && !font->family[len])
            return font->n_faces ? font : NULL;
    }

    struct ba_font **grown = realloc(f->fonts, (f->n_fonts + 1) * sizeof(*grown));
    if (!grown)
        return NULL;
    f->fonts = grown;
    struct ba_font *font = calloc(1, sizeof(*font));
    if (!font)
        return NULL;
    font->family = ba_strndup(family, len);
    font->bold = bold;
    font->italic = italic;
    font->vertical = vertical;
    f->fonts[f->n_fonts++] = font;
    return font->family && add_face(f, font, 0) >= 0 ? font : NULL;
}

int ba_font_glyph(struct ba_fonts *f, struct ba_font *font, uint32_t cp, int *face)
{
    *face = 0;
    if (cp < 0x20)
        return 0;
    for (int i = 0; i < font->n_faces; i++) {
        pthread_mutex_lock(&font->faces[i]->lock);
        int glyph = char_index(font->faces[i]->ft, cp);
        pthread_mutex_unlock(&font->faces[i]->lock);
        if (glyph) {
            *face = i;
            return glyph;
        }
    }
    int added = add_face(f, font, cp);
    if (added < 0)
        return 0;
    *face = added;
    FT_Face ft = font->faces[added]->ft;
    pthread_mutex_lock(&font->faces[added]->lock);
    int glyph = char_index(ft, cp);
    for (int i = 0; !glyph && i < ft->num_charmaps; i++) {
        FT_Set_Charmap(ft, ft->charmaps[i]);
        glyph = char_index(ft, cp);
    }
    pthread_mutex_unlock(&font->faces[added]->lock);
    return glyph;
}

static void use_size(struct ba_face *face, double size)
{
    if (face->cur_size == size)
        return;
    FT_Size_RequestRec rq = {
        .type = FT_SIZE_REQUEST_TYPE_REAL_DIM,
        .height = lrint(size * 64),
    };
    FT_Request_Size(face->ft, &rq);
    face->cur_size = size;
}

static struct ba_metric *load_metric(struct ba_sized *s, uint32_t cp, hb_codepoint_t glyph)
{
    if (glyph >= (hb_codepoint_t) s->face->ft->num_glyphs)
        return NULL;
    struct ba_metric *m = &s->metrics[glyph];
    if (m->state)
        return m->state > 0 ? m : NULL;
    use_size(s->face, s->size);
    if (FT_Load_Glyph(s->face->ft, glyph, FT_LOAD_DEFAULT |
                      FT_LOAD_IGNORE_GLOBAL_ADVANCE_WIDTH | FT_LOAD_IGNORE_TRANSFORM)) {
        m->state = -1;
        return NULL;
    }
    const FT_Glyph_Metrics *g = &s->face->ft->glyph->metrics;
    bool rotate = s->face->vertical && cp >= BA_VERTICAL_FROM;
    *m = (struct ba_metric) {
        .adv_x = rotate ? g->vertAdvance : g->horiAdvance,
        .adv_y = g->vertAdvance,
        .bear_x = g->horiBearingX,
        .bear_y = g->horiBearingY,
        .vbear_x = g->vertBearingX,
        .vbear_y = g->vertBearingY,
        .width = g->width,
        .height = g->height,
        .state = 1,
    };
    return m;
}

static hb_bool_t cb_nominal(hb_font_t *hb, void *data, hb_codepoint_t cp,
                            hb_codepoint_t *glyph, void *user)
{
    (void) hb, (void) user;
    struct ba_sized *s = data;
    *glyph = char_index(s->face->ft, cp);
    if (!*glyph)
        return false;
    load_metric(s, cp, *glyph);
    return true;
}

static hb_bool_t cb_variation(hb_font_t *hb, void *data, hb_codepoint_t cp,
                              hb_codepoint_t var, hb_codepoint_t *glyph, void *user)
{
    (void) hb, (void) user;
    struct ba_sized *s = data;
    *glyph = FT_Face_GetCharVariantIndex(s->face->ft, cp, var);
    if (!*glyph)
        return false;
    load_metric(s, cp, *glyph);
    return true;
}

static hb_position_t cb_h_advance(hb_font_t *hb, void *data, hb_codepoint_t glyph, void *user)
{
    (void) hb, (void) user;
    struct ba_metric *m = load_metric(data, 0, glyph);
    return m ? m->adv_x : 0;
}

static hb_position_t cb_v_advance(hb_font_t *hb, void *data, hb_codepoint_t glyph, void *user)
{
    (void) hb, (void) user;
    struct ba_metric *m = load_metric(data, 0, glyph);
    return m ? m->adv_y : 0;
}

static hb_bool_t cb_v_origin(hb_font_t *hb, void *data, hb_codepoint_t glyph,
                             hb_position_t *x, hb_position_t *y, void *user)
{
    (void) hb, (void) user;
    struct ba_metric *m = load_metric(data, 0, glyph);
    if (!m)
        return false;
    *x = m->bear_x - m->vbear_x;
    *y = m->bear_y + m->vbear_y;
    return true;
}

static hb_position_t cb_kerning(hb_font_t *hb, void *data, hb_codepoint_t a,
                                hb_codepoint_t b, void *user)
{
    (void) hb, (void) user;
    struct ba_sized *s = data;
    FT_Vector kern;
    use_size(s->face, s->size);
    return FT_Get_Kerning(s->face->ft, a, b, FT_KERNING_DEFAULT, &kern) ? 0 : kern.x;
}

static hb_bool_t cb_extents(hb_font_t *hb, void *data, hb_codepoint_t glyph,
                            hb_glyph_extents_t *ext, void *user)
{
    (void) hb, (void) user;
    struct ba_metric *m = load_metric(data, 0, glyph);
    if (!m)
        return false;
    *ext = (hb_glyph_extents_t) {m->bear_x, m->bear_y, m->width, -m->height};
    return true;
}

static hb_bool_t cb_contour_point(hb_font_t *hb, void *data, hb_codepoint_t glyph,
                                  unsigned idx, hb_position_t *x, hb_position_t *y,
                                  void *user)
{
    (void) hb, (void) user;
    struct ba_sized *s = data;
    use_size(s->face, s->size);
    if (FT_Load_Glyph(s->face->ft, glyph, FT_LOAD_DEFAULT |
                      FT_LOAD_IGNORE_GLOBAL_ADVANCE_WIDTH | FT_LOAD_IGNORE_TRANSFORM))
        return false;
    const FT_Outline *o = &s->face->ft->glyph->outline;
    if (idx >= (unsigned) o->n_points)
        return false;
    *x = o->points[idx].x;
    *y = o->points[idx].y;
    return true;
}

void ba_fonts_lock(struct ba_fonts *f)
{
    pthread_mutex_lock(&f->lock);
}

void ba_fonts_unlock(struct ba_fonts *f)
{
    pthread_mutex_unlock(&f->lock);
}

static struct ba_sized *find_sized(struct ba_face *face, double size)
{
    struct ba_sized *s = __atomic_load_n(&face->sized, __ATOMIC_ACQUIRE);
    while (s && s->size != size)
        s = s->next;
    return s;
}

static struct ba_sized *add_sized(struct ba_fonts *f, struct ba_face *face, double size)
{
    struct ba_sized *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->metrics = calloc(face->ft->num_glyphs + 1, sizeof(*s->metrics));
    if (!s->metrics) {
        free(s);
        return NULL;
    }
    use_size(face, size);
    s->face = face;
    s->size = size;
    s->ft = face->ft->size->metrics;
    s->hb = hb_font_create_sub_font(face->hb);
    hb_font_set_funcs(s->hb, f->funcs, s, NULL);
    uint64_t upem = face->ft->units_per_EM;
    hb_font_set_scale(s->hb, (uint64_t) s->ft.x_scale * upem >> 16,
                      (uint64_t) s->ft.y_scale * upem >> 16);
    hb_font_set_ppem(s->hb, s->ft.x_ppem, s->ft.y_ppem);
    s->next = face->sized;
    __atomic_store_n(&face->sized, s, __ATOMIC_RELEASE);
    return s;
}

struct ba_sized *ba_face_sized(struct ba_fonts *f, struct ba_face *face, double size)
{
    struct ba_sized *s = find_sized(face, size);
    if (s)
        return s;
    pthread_mutex_lock(&face->lock);
    s = find_sized(face, size);
    if (!s)
        s = add_sized(f, face, size);
    pthread_mutex_unlock(&face->lock);
    return s;
}

static bool deco_line(struct ba_outline *out, int32_t adv, int64_t scale,
                      int pos, int thick, bool flip)
{
    int64_t size = (thick * scale + 0x8000) >> 16;
    int64_t top = -((pos * scale + 0x8000) >> 16) - (size >> 1);
    if (top < -BA_COORD_MAX || top + size > BA_COORD_MAX)
        return true;
    return ba_outline_rect(out, 0, flip ? top + size : top, adv, flip ? top : top + size);
}

bool ba_glyph_outline(struct ba_sized *s, int glyph, int hinting, int deco,
                      struct ba_outline *out, int32_t *advance)
{
    FT_Int32 flags = FT_LOAD_NO_BITMAP | FT_LOAD_IGNORE_GLOBAL_ADVANCE_WIDTH |
                     FT_LOAD_IGNORE_TRANSFORM;
    switch (hinting) {
    case ASS_HINTING_NONE:   flags |= FT_LOAD_NO_HINTING; break;
    case ASS_HINTING_LIGHT:  flags |= FT_LOAD_FORCE_AUTOHINT | FT_LOAD_TARGET_LIGHT; break;
    case ASS_HINTING_NORMAL: flags |= FT_LOAD_FORCE_AUTOHINT; break;
    }
    FT_Face ft = s->face->ft;
    use_size(s->face, s->size);
    if (FT_Load_Glyph(ft, glyph, flags) || ft->glyph->format != FT_GLYPH_FORMAT_OUTLINE)
        return false;

    FT_Outline *src = &ft->glyph->outline;
    if (s->face->fake_italic) {
        FT_Matrix slant = {0x10000, face_postscript(ft) ? 0x2d24 : 0x5700, 0, 0x10000};
        FT_Outline_Transform(src, &slant);
    }
    int64_t scale = s->ft.y_scale;
    if (s->face->fake_bold)
        FT_Outline_Embolden(src, FT_MulFix(ft->units_per_EM, scale) / 64);

    int32_t adv = ft->glyph->advance.x;
    if (deco & DECO_ROTATE)
        adv = (ft->glyph->linearVertAdvance + 512) >> 10;
    *advance = adv;
    if (!ba_outline_from_ft(out, src))
        goto fail;

    TT_OS2 *os2 = os2_table(ft);
    if (deco & DECO_ROTATE) {
        int64_t desc = os2 ? (os2->sTypoDescender * scale + 0x8000) >> 16 : 0;
        if (!ba_outline_rotate90(out, ft->glyph->metrics.vertAdvance + desc, -desc))
            goto fail;
    }
    if (adv <= 0)
        return true;
    bool flip = FT_Outline_Get_Orientation(src) != FT_ORIENTATION_TRUETYPE;
    TT_Postscript *post = FT_Get_Sfnt_Table(ft, FT_SFNT_POST);
    if ((deco & DECO_UNDERLINE) && post && post->underlinePosition <= 0 &&
        post->underlineThickness > 0 &&
        !deco_line(out, adv, scale, post->underlinePosition, post->underlineThickness, flip))
        goto fail;
    if ((deco & DECO_STRIKE) && os2 && os2->yStrikeoutPosition >= 0 &&
        os2->yStrikeoutSize > 0 &&
        !deco_line(out, adv, scale, os2->yStrikeoutPosition, os2->yStrikeoutSize, flip))
        goto fail;
    return true;

fail:
    ba_outline_free(out);
    return false;
}

struct ba_fonts *ba_fonts_create(ASS_Library *lib, FT_Library ft, const char *family,
                                 const char *path, const char *config, int provider)
{
    struct ba_fonts *f = calloc(1, sizeof(*f));
    if (!f)
        return NULL;
    pthread_mutex_init(&f->lock, NULL);
    f->lib = lib;
    f->ft = ft;
    f->default_family = family ? strdup(family) : NULL;
    f->default_path = path ? strdup(path) : NULL;
    f->funcs = hb_font_funcs_create();
    hb_font_funcs_set_nominal_glyph_func(f->funcs, cb_nominal, NULL, NULL);
    hb_font_funcs_set_variation_glyph_func(f->funcs, cb_variation, NULL, NULL);
    hb_font_funcs_set_glyph_h_advance_func(f->funcs, cb_h_advance, NULL, NULL);
    hb_font_funcs_set_glyph_v_advance_func(f->funcs, cb_v_advance, NULL, NULL);
    hb_font_funcs_set_glyph_v_origin_func(f->funcs, cb_v_origin, NULL, NULL);
    hb_font_funcs_set_glyph_h_kerning_func(f->funcs, cb_kerning, NULL, NULL);
    hb_font_funcs_set_glyph_extents_func(f->funcs, cb_extents, NULL, NULL);
    hb_font_funcs_set_glyph_contour_point_func(f->funcs, cb_contour_point, NULL, NULL);
    hb_font_funcs_make_immutable(f->funcs);

    pthread_mutex_lock(&lib->fonts_lock);
    if (!lib->fonts_dir_loaded) {
        if (lib->fonts_dir && *lib->fonts_dir)
            ba_list_dir(lib->fonts_dir, load_file, lib);
        lib->fonts_dir_loaded = true;
    }
    ba_fonts_update(f);
    pthread_mutex_unlock(&lib->fonts_lock);
    f->sys = ba_sysfont_open(provider);
#ifdef BA_FONTCONFIG
    if ((provider == ASS_FONTPROVIDER_AUTODETECT && !f->sys) ||
        provider == ASS_FONTPROVIDER_FONTCONFIG)
        fc_scan(f, config);
    f->has_sorter = f->fc && !pthread_create(&f->sorter, NULL, sort_fallbacks, f);
#else
    (void) config;
#endif
    return f;
}

static void free_face(struct ba_face *face)
{
    for (struct ba_sized *s = face->sized, *next; s; s = next) {
        next = s->next;
        hb_font_destroy(s->hb);
        free(s->metrics);
        free(s);
    }
    hb_font_destroy(face->hb);
    pthread_mutex_destroy(&face->lock);
    FT_Done_Face(face->ft);
    free(face);
}

void ba_fonts_free(struct ba_fonts *f)
{
    if (!f)
        return;
#ifdef BA_FONTCONFIG
    wait_for_fallbacks(f);
#endif
    for (int i = 0; i < f->n_fonts; i++) {
        for (int j = 0; j < f->fonts[i]->n_faces; j++)
            free_face(f->fonts[i]->faces[j]);
        free(f->fonts[i]->family);
        free(f->fonts[i]);
    }
    free(f->fonts);
    for (int i = 0; i < f->n_entries; i++)
        free_entry(&f->entries[i]);
    free(f->entries);
    if (f->default_probe.face)
        FT_Done_Face(f->default_probe.face);
    for (int i = 0; i < TV_FILES; i++) {
        if (f->tv[i].face)
            FT_Done_Face(f->tv[i].face);
    }
    names_free(&f->searched);
    ba_sysfont_close(f->sys);
    free(f->default_family);
    free(f->default_path);
    hb_font_funcs_destroy(f->funcs);
#ifdef BA_FONTCONFIG
    if (f->fallback_chars)
        FcCharSetDestroy(f->fallback_chars);
    if (f->fallbacks)
        FcFontSetDestroy(f->fallbacks);
    if (f->fc)
        FcConfigDestroy(f->fc);
#endif
    pthread_mutex_destroy(&f->lock);
    free(f);
}
