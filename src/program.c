#include <stdlib.h>
#include <string.h>

#include "crumb.h"
#include "num.h"
#include "cpu.h"
#include "program.h"
#include "spare.h"

#define MAX_ARGS 7

struct arg {
    const char *start, *end;
};

enum argkind {
    ARG_NUM, ARG_SIZE, ARG_INT, ARG_COLOR, ARG_ALPHA, ARG_STR,
    ARG_POINT, ARG_MOVE, ARG_FADE, ARG_CLIP, ARG_ANIM,
};

struct tag {
    char name[6];
    uint8_t code, kind, sel;
};

#define TAGS(...) (const struct tag[]) {__VA_ARGS__, {""}}

static const struct tag *const tags[128] = {
    ['x'] = TAGS({"xbord", OP_XBORD, ARG_NUM}, {"xshad", OP_XSHAD, ARG_NUM}),
    ['y'] = TAGS({"ybord", OP_YBORD, ARG_NUM}, {"yshad", OP_YSHAD, ARG_NUM}),
    ['f'] = TAGS({"fax", OP_FAX, ARG_NUM}, {"fay", OP_FAY, ARG_NUM},
        {"fscx", OP_FSCX, ARG_NUM}, {"fscy", OP_FSCY, ARG_NUM},
        {"fsc", OP_FSC, ARG_NUM}, {"fsp", OP_FSP, ARG_NUM}, {"fs", OP_FS, ARG_SIZE},
        {"frx", OP_FRX, ARG_NUM}, {"fry", OP_FRY, ARG_NUM}, {"frz", OP_FRZ, ARG_NUM},
        {"fr", OP_FRZ, ARG_NUM}, {"fn", OP_FN, ARG_STR}, {"fade", OP_FADE, ARG_FADE},
        {"fad", OP_FADE, ARG_FADE}, {"fe", OP_FE, ARG_INT}),
    ['i'] = TAGS({"iclip", OP_CLIP, ARG_CLIP, 1}, {"i", OP_I, ARG_INT}),
    ['b'] = TAGS({"blur", OP_BLUR, ARG_NUM}, {"bord", OP_BORD, ARG_NUM},
        {"be", OP_BE, ARG_NUM}, {"b", OP_B, ARG_INT}),
    ['m'] = TAGS({"move", OP_MOVE, ARG_MOVE}),
    ['a'] = TAGS({"alpha", OP_ALPHA_ALL, ARG_ALPHA}, {"an", OP_ALIGN, ARG_INT, 1},
        {"a", OP_ALIGN, ARG_INT, 0}),
    ['p'] = TAGS({"pos", OP_POS, ARG_POINT}, {"pbo", OP_PBO, ARG_NUM},
        {"p", OP_P, ARG_INT}),
    ['o'] = TAGS({"org", OP_ORG, ARG_POINT}),
    ['t'] = TAGS({"t", OP_ANIM, ARG_ANIM}),
    ['c'] = TAGS({"clip", OP_CLIP, ARG_CLIP, 0}, {"c", OP_COLOR, ARG_COLOR, 0}),
    ['1'] = TAGS({"1c", OP_COLOR, ARG_COLOR, 0}, {"1a", OP_ALPHA, ARG_ALPHA, 0}),
    ['2'] = TAGS({"2c", OP_COLOR, ARG_COLOR, 1}, {"2a", OP_ALPHA, ARG_ALPHA, 1}),
    ['3'] = TAGS({"3c", OP_COLOR, ARG_COLOR, 2}, {"3a", OP_ALPHA, ARG_ALPHA, 2}),
    ['4'] = TAGS({"4c", OP_COLOR, ARG_COLOR, 3}, {"4a", OP_ALPHA, ARG_ALPHA, 3}),
    ['r'] = TAGS({"r", OP_RESET, ARG_STR}),
    ['k'] = TAGS({"kt", OP_KT, ARG_NUM}, {"kf", OP_KF, ARG_NUM}, {"ko", OP_KO, ARG_NUM},
        {"k", OP_K, ARG_NUM}),
    ['K'] = TAGS({"K", OP_KF, ARG_NUM}),
    ['s'] = TAGS({"shad", OP_SHAD, ARG_NUM}, {"s", OP_S, ARG_INT}),
    ['u'] = TAGS({"u", OP_U, ARG_INT}),
    ['q'] = TAGS({"q", OP_Q, ARG_INT}),
};

static struct ba_op *emit(struct ba_program *prog, int code, int32_t anim)
{
    struct ba_op *op = &prog->ops[prog->n_ops++];
    *op = (struct ba_op) {.code = code, .anim = anim, .over = INT32_MAX};
    return op;
}

static void push_arg(struct arg *args, int *n, const char *start, const char *end)
{
    if (*n > MAX_ARGS)
        return;
    while (end > start && (end[-1] == ' ' || end[-1] == '\t'))
        end--;
    if (end > start)
        args[(*n)++] = (struct arg) {start, end};
}

static double arg_num(struct arg a)
{
    return ba_strtod(a.start, NULL);
}

static int32_t arg_int(struct arg a)
{
    return ba_strtoi32(a.start, 10);
}

static int32_t arg_hex(struct arg a)
{
    const char *s = a.start;
    while (*s == '&' || *s == 'H')
        s++;
    return ba_strtoi32(s, 16);
}

static uint32_t bswap(uint32_t v)
{
    return v >> 24 | (v >> 8 & 0xff00) | (v & 0xff00) << 8 | v << 24;
}

static struct ba_str slice(const struct ba_program *prog, const char *start, const char *end)
{
    return (struct ba_str) {start - prog->text, end - start};
}

static const struct tag *match_tag(const char **p)
{
    const struct tag *tag = (uint8_t) **p < 128 ? tags[(uint8_t) **p] : NULL;
    for (; tag && *tag->name; tag++) {
        const char *s = *p, *t = tag->name;
        while (*t && *s == *t)
            s++, t++;
        if (!*t) {
            *p = s;
            return tag;
        }
    }
    return NULL;
}

// Are a, b and c missing from 16 characters?
INLINE bool plain16(const char *s, char a, char b, char c)
{
    typedef uint8_t bytes16 __attribute__((vector_size(16)));
    typedef uint64_t words __attribute__((vector_size(16)));
    bytes16 v;
    memcpy(&v, s, sizeof(v));
    words odd = (words) ((v == a) | (v == b) | (v == c));
    return !(odd[0] | odd[1]);
}

static const char *split_args(const char *q, const char *end, struct arg *args,
                              int *n, bool *has_tags)
{
    for (;;) {
        if (q != end)
            q = ba_skip_ws(q);
        const char *r = q;
        while (end - r >= 16 && plain16(r, ',', '\\', ')'))
            r += 16;
        while (r != end && *r != ',' && *r != '\\' && *r != ')')
            r++;
        if (r != end && *r == ',') {
            push_arg(args, n, q, r);
            q = r + 1;
            continue;
        }
        if (r != end && *r == '\\') {
            *has_tags = true;
            const char *paren = memchr(r, ')', end - r);
            r = paren ? paren : end;
        }
        push_arg(args, n, q, r);
        return r != end ? r + 1 : r;
    }
}

static void compile_simple(struct ba_program *prog, const struct tag *tag,
                           const struct arg *args, int n, int32_t anim)
{
    bool ok = true;
    switch (tag->kind) {
    case ARG_POINT: ok = n == 2; break;
    case ARG_MOVE:  ok = n == 4 || n == 6; break;
    case ARG_FADE:  ok = n == 2 || n == 7; break;
    case ARG_CLIP:  ok = n == 1 || n == 2 || n == 4; break;
    }
    if (!ok)
        return;

    struct ba_op *op = emit(prog, tag->code, anim);
    op->sel = tag->sel;
    op->has_arg = n > 0;

    switch (tag->kind) {
    case ARG_SIZE:
        op->sel = *args->start == '+' || *args->start == '-';
        op->d = arg_num(args[0]);
        break;
    case ARG_NUM:
        op->d = arg_num(args[0]);
        break;
    case ARG_INT:
        op->i = arg_int(args[0]);
        break;
    case ARG_COLOR:
        op->color = bswap(arg_hex(args[0]));
        break;
    case ARG_ALPHA:
        op->i = arg_hex(args[0]);
        break;
    case ARG_STR: {
        const char *s = args->start;
        if (tag->code == OP_FN && n) {
            op->has_arg = strncmp(s, "0", args->end - s) != 0;
            s = ba_skip_ws(s);
        }
        if (op->has_arg)
            op->str = slice(prog, s, args->end);
        break;
    }
    case ARG_POINT:
        op->pt[0] = arg_num(args[0]);
        op->pt[1] = arg_num(args[1]);
        break;
    case ARG_MOVE:
        op->move.x1 = arg_num(args[0]);
        op->move.y1 = arg_num(args[1]);
        op->move.x2 = arg_num(args[2]);
        op->move.y2 = arg_num(args[3]);
        if (n == 6) {
            int32_t t1 = arg_int(args[4]), t2 = arg_int(args[5]);
            op->t1 = t1 < t2 ? t1 : t2;
            op->t2 = t1 < t2 ? t2 : t1;
        }
        prog->time_varying = true;
        break;
    case ARG_FADE:
        op->fade.simple = n == 2;
        if (n == 2) {
            op->fade.a[0] = op->fade.a[2] = 0xff;
            op->fade.t[0] = op->fade.t[3] = -1;
            op->fade.t[1] = arg_int(args[0]);
            op->fade.t[2] = arg_int(args[1]);
        } else {
            for (int i = 0; i < 3; i++)
                op->fade.a[i] = arg_int(args[i]);
            for (int i = 0; i < 4; i++)
                op->fade.t[i] = arg_int(args[3 + i]);
            op->fade.simple = op->fade.t[0] == -1 && op->fade.t[3] == -1;
        }
        prog->time_varying = true;
        break;
    case ARG_CLIP:
        if (n == 4) {
            for (int i = 0; i < 4; i++)
                op->rect[i] = arg_int(args[i]);
            break;
        }
        op->code = OP_VCLIP;
        op->vclip.scale = n == 2 ? arg_int(args[0]) : 1;
        if (op->vclip.scale < 1)
            op->vclip.scale = 1;
        op->vclip.text = slice(prog, args[n - 1].start, args[n - 1].end);
        break;
    }
}

static int32_t compile_anim(struct ba_program *prog, const struct arg *args, int n)
{
    struct ba_anim anim = {.accel = 1};
    if (n == 4) {
        anim.t1 = arg_int(args[0]);
        anim.t2 = arg_int(args[1]);
        anim.accel = arg_num(args[2]);
    } else if (n == 3) {
        anim.t1 = ba_dtoi32(arg_num(args[0]));
        anim.t2 = ba_dtoi32(arg_num(args[1]));
    } else if (n == 2) {
        anim.accel = arg_num(args[0]);
    }
    prog->time_varying = true;
    emit(prog, OP_ANIM, -1);
    prog->anims[prog->n_anims] = anim;
    return prog->n_anims++;
}

static void compile_tags(struct ba_program *prog, const char *p, const char *end,
                         int32_t anim, bool nested)
{
    for (const char *q; p < end; p = q) {
        p = memchr(p, '\\', end - p);
        if (!p)
            return;
        p++;
        if (p != end)
            p = ba_skip_ws(p);

        q = p;
        while (q != end && *q != '(' && *q != '\\')
            q++;
        if (q == p)
            continue;

        const char *name_end = q;
        struct arg args[MAX_ARGS + 1];
        args[0] = (struct arg) {"", ""};       // the only one read when missing
        int n = 0;
        bool has_tags = false;
        if (q != end && *q == '(')
            q = split_args(q + 1, end, args, &n, &has_tags);

        const struct tag *tag = match_tag(&p);
        if (!tag)
            continue;
        if (tag->kind < ARG_POINT)
            push_arg(args, &n, p, name_end);
        if (tag->kind != ARG_ANIM) {
            compile_simple(prog, tag, args, n, anim);
            continue;
        }

        int32_t inner = compile_anim(prog, args, n);
        if (nested)
            anim = inner;
        if (n < 1 || n > 4 || !has_tags)
            continue;
        if (args[n - 1].end < end) {
            compile_tags(prog, args[n - 1].start, args[n - 1].end, inner, true);
        } else {
            anim = inner;
            nested = true;
            q = args[n - 1].start;
        }
    }
}

static uint32_t next_utf8(const char **str)
{
    const uint8_t *s = (const uint8_t *) *str;
    uint32_t c = *s++;
    int len = c < 0x80 ? 0 : c < 0xc0 ? -1 : c < 0xe0 ? 1 : c < 0xf0 ? 2 :
              c < 0xf8 ? 3 : c < 0xfc ? 4 : -1;
    if (len <= 0) {
        *str += 1;
        return c;
    }
    uint32_t v = c & (0x3f >> len);
    for (int i = 0; i < len; i++, s++) {
        if ((*s & 0xc0) != 0x80) {
            *str += 1;
            return c;
        }
        v = v << 6 | (*s & 0x3f);
    }
    if ((*s & 0xc0) == 0x80) {
        *str += 1;
        return c;
    }
    *str = (const char *) s;
    return v;
}

static uint32_t next_char(const char **str)
{
    const char *p = *str;
    if (*p == '\t') {
        *str += 1;
        return ' ';
    }
    if (*p == '\\') {
        uint32_t esc = 0;
        switch (p[1]) {
        case 'N': esc = '\n'; break;
        case 'n': esc = BA_SOFT_BREAK; break;
        case 'h': esc = 0xa0; break;
        case '{': esc = '{'; break;
        case '}': esc = '}'; break;
        }
        if (esc) {
            *str += 2;
            return esc;
        }
    }
    return next_utf8(str);
}

static bool starts_hard_tag(const char *p)
{
    static const char *const names[] = {"pos", "move", "clip", "iclip", "org", "p"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (*p == *names[i] && !strncmp(p, names[i], strlen(names[i])))
            return true;
    }
    return false;
}

static bool has_hard_overrides(const char *s)
{
    while (*s) {
        if (s[0] == '\\' && s[1]) {
            s += 2;
        } else if (*s++ == '{') {
            for (; *s && *s != '}'; s++) {
                if (*s == '\\' && starts_hard_tag(s + 1))
                    return true;
            }
        }
    }
    return false;
}

static int drawing_mode(const struct ba_program *prog, uint32_t from, int mode)
{
    for (uint32_t i = from; i < prog->n_ops; i++) {
        if (prog->ops[i].code == OP_P)
            mode = prog->ops[i].i > 0;
    }
    return mode;
}

static bool sets_all(const struct ba_op *op)
{
    switch (op->code) {
    case OP_COLOR: case OP_ALPHA: case OP_BLUR: case OP_BORD:
    case OP_FRX: case OP_FRY: case OP_FRZ: case OP_FSCX: case OP_FSCY:
        return op->has_arg;
    }
    return false;
}

// Karaoke effects are chains of a dozen steps for the same property. Once a step is
// done, the ones before it have no effect any more.
static void find_replaced(struct ba_program *prog, uint32_t from)
{
    int32_t done[OP_Q + 1][4];
    if (prog->n_ops - from < 2)
        return;
    for (int i = 0; i <= OP_Q; i++)
        for (int k = 0; k < 4; k++)
            done[i][k] = INT32_MAX;
    for (uint32_t i = prog->n_ops; i-- > from;) {
        struct ba_op *op = &prog->ops[i];
        if (!sets_all(op))
            continue;
        int32_t *at = &done[op->code][op->sel & 3], end = INT32_MIN;
        op->over = *at;
        if (op->anim >= 0) {
            const struct ba_anim *a = &prog->anims[op->anim];
            end = !a->t2 ? INT32_MAX : a->t1 > a->t2 ? a->t1 : a->t2;
        }
        *at = end < *at ? end : *at;
    }
}

static void compile_text(struct ba_program *prog, const char *last_open, const char *last_brace,
                         const char *stop)
{
    const char *p = prog->text;
    int drawing = 0;

    while (*p) {
        struct ba_span span = {.op = prog->n_ops, .cp = prog->n_cps};
        while (*p == '{' && last_brace && p < last_brace) {
            uint32_t from = prog->n_ops;
            const char *close = strchr(p, '}');
            compile_tags(prog, p, close, -1, false);
            drawing = drawing_mode(prog, from, drawing);
            p = close + 1;
        }
        span.n_ops = prog->n_ops - span.op;
        find_replaced(prog, span.op);

        bool ended = false;
        if (*p && drawing) {
            const char *q = last_open && last_open > p ? strchr(p + 1, '{') : stop;
            span.drawing = slice(prog, p, q);
            p = q;
        } else {
            while (*p && !(*p == '{' && last_brace && p < last_brace)) {
                uint32_t cp = next_char(&p);
                if (!cp) {
                    ended = true;
                    break;
                }
                prog->cps[prog->n_cps++] = cp;
            }
            span.n_cps = prog->n_cps - span.cp;
        }

        prog->spans[prog->n_spans++] = span;
        if (ended)
            break;
    }
}

static void lay(struct ba_program *prog, size_t tags, size_t anims, size_t spans)
{
    prog->ops = (struct ba_op *) (prog + 1);
    prog->anims = (struct ba_anim *) (prog->ops + tags);
    prog->spans = (struct ba_span *) (prog->anims + anims);
    prog->cps = (uint32_t *) (prog->spans + spans);
}

struct census {
    size_t tags, anims, spans;      // at most
    const char *last_open, *last_brace;
};

typedef uint8_t bytes16 __attribute__((vector_size(16)));
typedef uint64_t words2 __attribute__((vector_size(16)));

static unsigned sum16(bytes16 ones)
{
    words2 w = (words2) ones;
    uint64_t two = w[0] + w[1];     // at most 2 in each byte
    return two * UINT64_C(0x0101010101010101) >> 56;
}

static void count_more(struct census *n, const char *text, size_t len)
{
    size_t i = 0;
    for (; i + 16 <= len; i += 16) {
        bytes16 v, next;
        memcpy(&v, text + i, 16);
        memcpy(&next, text + i + 1, 16);        // the text ends in a 0
        bytes16 tag = v == '\\', brace = (v | 6) == '\x7f';
        words2 any = (words2) (tag | brace);
        if (!(any[0] | any[1]))
            continue;
        n->tags += sum16(tag & 1);
        n->anims += sum16(tag & ((next == 't') | (next == ' ') | (next == '\t')) & 1);
        words2 braces = (words2) brace;
        for (int k = 0; (braces[0] | braces[1]) && k < 16; k++) {
            char c = text[i + k];
            n->spans += c == '{' || c == '}';
            n->last_open = c == '{' ? text + i + k : n->last_open;
            n->last_brace = c == '}' ? text + i + k : n->last_brace;
        }
    }
    for (; i < len; i++) {
        char c = text[i];
        n->tags += c == '\\';
        n->anims += c == '\\' && *ba_skip_ws(text + i + 1) == 't';
        n->spans += c == '{' || c == '}';
        n->last_open = c == '{' ? text + i : n->last_open;
        n->last_brace = c == '}' ? text + i : n->last_brace;
    }
}

struct ba_program *ba_compile(const char *text, size_t len)
{
    struct census n = {.spans = 1};
    count_more(&n, text, len);
    size_t tags = n.tags, anims = n.anims, spans = n.spans;
    size_t room, most = sizeof(struct ba_program) + tags * sizeof(struct ba_op) +
                        anims * sizeof(struct ba_anim) + spans * sizeof(struct ba_span) +
                        len * sizeof(uint32_t);
    struct ba_program *prog = (struct ba_program *) ba_spare_get(most, &room);
    if (!prog)
        return NULL;
    *prog = (struct ba_program) {.text = text, .hard_overrides = has_hard_overrides(text)};
    lay(prog, tags, anims, spans);
    compile_text(prog, n.last_open, n.last_brace, text + len);
    size_t size = (char *) (prog->cps + prog->n_cps) - (char *) prog;
    struct ba_program *fit = ba_crumb_get(size);
    if (fit) {
        memcpy(fit, prog, size);
        lay(fit, tags, anims, spans);
    }
    ba_spare_put((uint8_t *) prog, room);
    return fit;
}
