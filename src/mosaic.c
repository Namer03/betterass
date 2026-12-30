#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mosaic.h"
#include "neon.h"
#include "unpack.h"

#define HEAD_MAX 512
#define UNIT_MAX 128

static const int8_t hex_digit[256] = {
#define D(c, v) [c] = (v) + 1
    D('0', 0), D('1', 1), D('2', 2), D('3', 3), D('4', 4), D('5', 5), D('6', 6), D('7', 7),
    D('8', 8), D('9', 9), D('a', 10), D('b', 11), D('c', 12), D('d', 13), D('e', 14),
    D('f', 15), D('A', 10), D('B', 11), D('C', 12), D('D', 13), D('E', 14), D('F', 15),
#undef D
};

static inline bool same(const char *a, const char *b, int n)
{
    uint64_t x, y;
    if (n < 8)
        return !memcmp(a, b, n);
    for (int i = 0; i + 8 < n; i += 8) {
        memcpy(&x, a + i, 8);
        memcpy(&y, b + i, 8);
        if (x != y)
            return false;
    }
    memcpy(&x, a + n - 8, 8);
    memcpy(&y, b + n - 8, 8);
    return x == y;
}

static inline bool read_tint(const char *p, uint32_t *color)
{
    uint32_t v = 0;
    int bad = 0;
    for (int i = 0; i < 6; i++) {
        int d = hex_digit[(uint8_t) p[i]] - 1;
        bad |= d;
        v = v << 4 | (d & 15);
    }
    *color = 0xff000000 | (v & 0xff) << 16 | (v & 0xff00) | v >> 16;
    return bad >= 0;
}

static bool more_rows(struct ba_tiler *t)
{
    int room = t->row_room ? t->row_room * 2 : 128;
    int cols = t->m.cols ? t->m.cols : 8192;
    uint32_t *px = realloc(t->m.px, (size_t) room * cols * sizeof(*px));
    if (!px)
        return false;
    t->m.px = px;
    t->row_room = room;
    return true;
}

static bool end_row(struct ba_tiler *t)
{
    if (!t->col)
        return false;
    if (!t->m.rows)
        t->m.cols = t->col;
    uint32_t *row = t->m.px + (size_t) t->m.rows * t->m.cols;
    memset(row + t->col, 0, (t->m.cols - t->col) * sizeof(*row));
    t->m.rows++;
    t->col = 0;
    return t->m.rows < t->row_room || more_rows(t);
}

static bool put(struct ba_tiler *t)
{
    if (t->col >= (t->m.cols ? t->m.cols : 8192))
        return false;
    t->m.px[(size_t) t->m.rows * t->m.cols + t->col++] = t->color;
    return true;
}

static bool allowed(const char *tag, int n)
{
    static const char *const names[] = {
        "pos", "an", "bord", "shad", "3c", "4c", "fscx", "fscy",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        int len = strlen(names[i]);
        if (n > len && !memcmp(tag, names[i], len))
            return true;
    }
    return false;
}

struct unit {
    bool row_end;
    int tints, hole;
};

static bool read_tag(struct ba_tiler *t, const char *text, const char *p, const char *end,
                     struct unit *u, bool head)
{
    int n = end - p;
    if (n == 2 && *p == 'p' && p[1] >= '0' && p[1] <= '9') {
        t->drawing = p[1] != '0';
        if (!t->drawing)
            return true;
        if (head)
            t->scale = p[1];
        return p[1] == t->scale;
    }
    const char *c = *p == '1' ? p + 1 : p;
    if (c < end && *c == 'c') {
        for (c++; c < end && (*c == '&' || *c == 'H'); c++)
            continue;
        if (end - c < 6 || !read_tint(c, &t->color) || (end - c > 6 && c[6] != '&'))
            return false;
        u->tints++;
        u->hole = c - text;
        return true;
    }
    return head && allowed(p, n);
}

static int read_unit(struct ba_tiler *t, const char *p, int len, struct unit *u, bool head)
{
    int i = 0;
    while (i < len) {
        if (p[i] == '{') {
            const char *close = memchr(p + i, '}', len - i);
            if (!close)
                return 0;
            const char *q = memchr(p + i, '\\', close - p - i);
            while (q) {
                const char *next = memchr(q + 1, '\\', close - q - 1);
                if (q + 1 == close || !read_tag(t, p, q + 1, next ? next : close, u, head))
                    return -1;
                q = next;
            }
            i = close + 1 - p;
        } else if (!t->drawing) {
            if (len - i < 2 || p[i] != '\\' || p[i + 1] != 'N' || u->row_end || head)
                return -1;
            u->row_end = true;
            if (!end_row(t))
                return -1;
            i += 2;
        } else {
            return i;
        }
    }
    return len;
}

static void learn(struct ba_tiler *t, const char *p, int n, const struct unit *u)
{
    if (u->row_end || u->tints > 1 || n > (int) sizeof(t->plain))
        return;
    t->look.known = false;
    if (u->tints) {
        memcpy(t->tint, p, n);
        t->tint_len = n;
        t->hole = u->hole;
    } else {
        memcpy(t->plain, p, n);
        t->plain_len = n;
    }
}

static size_t read_head(struct ba_tiler *t, const char *text, size_t len)
{
    int room = len < HEAD_MAX ? len : HEAD_MAX;
    struct unit u = {0};
    int at = read_unit(t, text, room, &u, true);
    const char *end = at > 0 && at < room ? memchr(text + at, '{', room - at) : NULL;
    int n = end ? end - text - at : 0;
    if (n < 8 || n > (int) sizeof(t->cell) || text[at] != 'm' || !u.tints || !more_rows(t))
        return 0;
    memcpy(t->cell, text + at, n);
    t->cell_len = n;
    t->m.sample = malloc(at + 3 * n + 64);
    if (!t->m.sample)
        return 0;
    sprintf(t->m.sample, "%.*s{\\p0}{\\p%c}%.*s{\\p0}\\N{\\p%c}%.*s{\\p0}", at + n, text, t->scale,
            n, t->cell, t->scale, n, t->cell);
    put(t);
    t->started = true;
    return at + n;
}

static const char *run_fast(struct ba_tiler *t, const char *p, const char *stop)
{
    int col = t->col, cols = t->m.cols ? t->m.cols : 8192;
    uint32_t *row = t->m.px + (size_t) t->m.rows * t->m.cols;
    uint32_t color = t->color;
    int plain = t->plain_len, tint = t->tint_len, tail = tint - t->hole - 6;
    while (p < stop && col < cols) {
        if (plain && p[plain] == '{' && same(p, t->plain, plain)) {
            p += plain;
        } else if (tint && p[tint] == '{' && same(p, t->tint, t->hole) &&
                   same(p + t->hole + 6, t->tint + t->hole + 6, tail)) {
            uint32_t c;
            if (!read_tint(p + t->hole, &c))
                break;
            color = c;
            p += tint;
        } else {
            break;
        }
        row[col++] = color;
    }
    t->col = col;
    t->color = color;
    return p;
}

#ifdef BA_NEON
#define BATCH 64

static void make_look(struct ba_tiler *t)
{
    struct ba_tile_look *l = &t->look;
    int plain = t->plain_len, tint = t->tint_len;
    memset(l, 0, sizeof(*l));
    l->known = true;
    if (plain > 63 || tint > 63 || !(plain | tint))
        return;
    memset(l->plain_mask, 255, plain + 1);
    memset(l->tint_mask, 255, tint + 1);
    memcpy(l->plain, t->plain, plain);
    memcpy(l->tint, t->tint, tint);
    l->plain[plain] = l->tint[tint] = '{';
    if (tint)
        memset(l->tint_mask + t->hole, 0, 6);
    if (!plain) {
        // each one starts with a brace, so nothing else can pass for a tinted one
        l->tell_tint = '{';
    } else if (!tint) {
        l->tell_tint = -1;
    } else {
        int i = 0;
        while (i < 64 && !(l->plain_mask[i] & l->tint_mask[i] & (l->plain[i] ^ l->tint[i])))
            i++;
        if (i == 64)
            return;
        l->tell = i;
        l->tell_tint = l->tint[i];
    }
    l->blocks = plain < 32 && tint < 48 ? 3 : 4;
}

// Reads `n` cells without looking at each whether it is right, only at all of them in the
// end. False if one was not, then nothing has changed but the pixels.
NEON_INLINE bool read_batch(const struct ba_tiler *t, const char **text, uint32_t *px, int n,
                            uint32x2_t *color, int blocks)
{
    const struct ba_tile_look *l = &t->look;
    const uint8_t *p = (const uint8_t *) *text;
    int plain = t->plain_len, tint = t->tint_len, tell = l->tell, tell_tint = l->tell_tint;
    int hole = t->hole, plain_blocks = blocks == 3 ? 2 : 4;
    uint8x16_t want_plain[4], want_tint[4], bad_plain[4], bad_tint[4];
    for (int i = 0; i < blocks; i++) {
        want_plain[i] = vld1q_u8(l->plain + 16 * i);
        want_tint[i] = vld1q_u8(l->tint + 16 * i);
        bad_plain[i] = bad_tint[i] = vdupq_n_u8(0);
    }
    const uint8x8_t zero = vdup_n_u8('0'), nine = vdup_n_u8(9), lower = vdup_n_u8(32);
    const uint8x8_t a = vdup_n_u8('a'), ten = vdup_n_u8(10);
    const uint32x2_t opaque = vdup_n_u32(0xff000000);
    uint8x8_t digits = vdup_n_u8(0);
    uint32x2_t c = *color;
    const uint32_t *end = px + n;
    do {
        if (p[tell] == tell_tint) {
            for (int i = 0; i < blocks; i++)
                bad_tint[i] = vorrq_u8(bad_tint[i], veorq_u8(vld1q_u8(p + 16 * i), want_tint[i]));
            uint8x8_t v = vld1_u8(p + hole), number = vsub_u8(v, zero);
            uint8x8_t letter = vqadd_u8(vsub_u8(vorr_u8(v, lower), a), ten);
            v = vbsl_u8(vcgt_u8(number, nine), letter, number);
            digits = vorr_u8(digits, v);
            // a pair of digits is a byte, the first one in the upper half
            uint16x4_t pair = vreinterpret_u16_u8(v);
            pair = vsra_n_u16(vshl_n_u16(pair, 4), pair, 8);
            v = vmovn_u16(vcombine_u16(pair, pair));
            c = vorr_u32(vreinterpret_u32_u8(v), opaque);
            p += tint;
        } else {
            for (int i = 0; i < plain_blocks; i++)
                bad_plain[i] = vorrq_u8(bad_plain[i],
                                        veorq_u8(vld1q_u8(p + 16 * i), want_plain[i]));
            p += plain;
        }
        vst1_lane_u32(px, c, 0);
    } while (++px != end);
    uint8x16_t bad = vcombine_u8(vand_u8(digits, vcreate_u8(0xf0f0f0f0f0f0)), vdup_n_u8(0));
    for (int i = 0; i < blocks; i++) {
        bad = vorrq_u8(bad, vandq_u8(bad_plain[i], vld1q_u8(l->plain_mask + 16 * i)));
        bad = vorrq_u8(bad, vandq_u8(bad_tint[i], vld1q_u8(l->tint_mask + 16 * i)));
    }
    if (!neon_zero(bad))
        return false;
    *text = (const char *) p;
    *color = c;
    return true;
}

// Like run_fast. Stops before the batch with the first cell that is not like the others.
static const char *run_wide(struct ba_tiler *t, const char *p, const char *stop)
{
    if (!t->look.known)
        make_look(t);
    int blocks = t->look.blocks, left = t->m.cols - t->col;
    if (!blocks || left < 4)
        return p;
    int most = t->plain_len > t->tint_len ? t->plain_len : t->tint_len;
    uint32_t *px = t->m.px + (size_t) t->m.rows * t->m.cols + t->col;
    uint32x2_t color = vdup_n_u32(t->color);
    int n = BATCH;
    while (1) {
        // run_fast is as quick for the last few
        while (n >= 4 && (n > left || n * most > stop - p))
            n >>= 1;
        if (n < 4 || !(blocks == 3 ? read_batch(t, &p, px, n, &color, 3) :
                                     read_batch(t, &p, px, n, &color, 4)))
            break;
        px += n;
        left -= n;
    }
    t->col = t->m.cols - left;
    t->color = vget_lane_u32(color, 0);
    return p;
}
#endif

size_t ba_tiler_feed(struct ba_tiler *t, const char *text, size_t len, bool last)
{
    const char *p = text, *end = text + len;
    if (t->broken)
        return len;
    if (!t->started) {
        if (len < HEAD_MAX && !last)
            return 0;
        size_t n = read_head(t, text, len);
        if (!n)
            goto broken;
        p += n;
    }
    while (p < end && (last || end - p >= UNIT_MAX)) {
        if (end - p >= UNIT_MAX) {
#ifdef BA_NEON
            p = run_wide(t, p, end - UNIT_MAX);
#endif
            p = run_fast(t, p, end - UNIT_MAX);
        }
        if (!last && end - p < UNIT_MAX)
            break;
        struct unit u = {0};
        int room = end - p < UNIT_MAX ? end - p : UNIT_MAX;
        int n = read_unit(t, p, room, &u, false);
        if (n == room && p + n == end)
            return len;
        if (n <= 0 || room - n < t->cell_len || memcmp(p + n, t->cell, t->cell_len) || !put(t))
            goto broken;
        n += t->cell_len;
        if (p + n < end && p[n] != '{')
            goto broken;
        learn(t, p, n, &u);
        p += n;
    }
    return p - text;

broken:
    t->broken = true;
    return len;
}

bool ba_tiler_finish(struct ba_tiler *t, struct ba_mosaic *out)
{
    if (t->started && !t->broken && t->col && !end_row(t))
        t->broken = true;
    if (!t->started || t->broken || t->m.cols < 2 || t->m.rows < 2) {
        ba_mosaic_free(&t->m);
        return false;
    }
    *out = t->m;
    return true;
}

void ba_mosaic_free(struct ba_mosaic *m)
{
    free(m->px);
    free(m->sample);
    *m = (struct ba_mosaic) {0};
}

bool ba_mosaic_parse(struct ba_mosaic *out, const char *text, size_t len)
{
    struct ba_tiler t = {0};
    ba_tiler_feed(&t, text, len, true);
    return ba_tiler_finish(&t, out);
}

struct unpacked {
    struct ba_tiler t;
    int skip_fields;
};

static size_t feed_unpacked(void *ctx, const char *text, size_t len, bool last)
{
    struct unpacked *u = ctx;
    size_t from = 0;
    for (; u->skip_fields && from < len; from++)
        u->skip_fields -= text[from] == ',';
    return from + ba_tiler_feed(&u->t, text + from, len - from, last);
}

bool ba_mosaic_inflate(struct ba_mosaic *out, const uint8_t *data, size_t len, int skip_fields)
{
    struct unpacked u = {.skip_fields = skip_fields};
    u.t.broken |= !ba_unpack(data, len, feed_unpacked, &u);
    return ba_tiler_finish(&u.t, out);
}
