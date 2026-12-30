#include <stdlib.h>
#include <string.h>

#include "neon.h"
#include "unpack.h"

#define WINDOW (32 << 10)
#define ROOM (96 << 10)
#define STEP (8 << 10)     // handed on at a time, while it is still in the first cache
#define SLACK 320       // the longest match and what the copying writes beyond it

#define LEN_BITS 11
#define DIST_BITS 8
#define LEN_ENTRIES 2400    // 2342 at most, see enough.c of zlib
#define DIST_ENTRIES 450    // 402

// An entry: the value or base from bit 16 on and the bits to drop in the lowest ones. A
// length has its extra bits in it already if they fit the index. If not, it is marked, the
// lowest bits count them too and those of the code are from bit 8 on. A distance has the
// number of its extra bits from bit 8 on. In an entry that points to a table of its own the
// lowest ones are the bits of its index.
#define LITERAL 0x80000000u
#define SPECIAL 0x8000u
#define TABLE 0x4000u
#define END 0x2000u
#define EXTRA 0x1000u

typedef size_t word;
#define WORD ((int) (8 * sizeof(word)))

struct bits {
    const uint8_t *in, *end;
    word buf;
    int n;
    bool tail;
    uint8_t rest[64];
};

struct tables {
    uint32_t len[LEN_ENTRIES], dist[DIST_ENTRIES];
};

static const uint16_t len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115,
    131, 163, 195, 227, 258,
};
static const uint8_t len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
};

// At least WORD - 8 bits are there afterwards. Reads up to 8 bytes from s->in on.
static inline void fill(struct bits *s)
{
    word v;
    memcpy(&v, s->in, sizeof(v));
    s->buf |= v << s->n;
    int bytes = (WORD - 1 - s->n) >> 3;
    s->in += bytes;
    s->n += 8 * bytes;
}

static inline void drop(struct bits *s, int n)
{
    s->buf >>= n;
    s->n -= n;
}

static inline uint32_t take(struct bits *s, int n)
{
    uint32_t v = s->buf & (((word) 1 << n) - 1);
    drop(s, n);
    return v;
}

// The last bytes are read from a copy with zeros after them.
static bool near_end(struct bits *s)
{
    if (s->tail)
        return s->in <= s->end + sizeof(word);
    if (s->end - s->in >= 32)
        return true;
    size_t n = s->end - s->in;
    memset(s->rest, 0, sizeof(s->rest));
    memcpy(s->rest, s->in, n);
    s->in = s->rest;
    s->end = s->rest + n;
    s->tail = true;
    return true;
}

static uint32_t entry_of(int symbol, uint32_t n, int kind)
{
    if (kind == 0)
        return (uint32_t) symbol << 16 | n << 8 | n;
    if (kind == 2) {
        uint32_t extra = symbol < 4 ? 0 : symbol / 2 - 1;
        uint32_t base = symbol < 4 ? symbol + 1u : ((2u + (symbol & 1)) << extra) + 1;
        return symbol > 29 ? SPECIAL : base << 16 | extra << 8 | n;
    }
    if (symbol < 256)
        return LITERAL | (uint32_t) symbol << 16 | n << 8 | n;
    if (symbol == 256)
        return SPECIAL | END | n << 8 | n;
    if (symbol > 285)
        return SPECIAL;
    uint32_t extra = len_extra[symbol - 257], base = (uint32_t) len_base[symbol - 257] << 16;
    return extra ? SPECIAL | EXTRA | base | n << 8 | (n + extra) : base | n;
}

// The entry for an index whose bits after the code are `next`.
static inline uint32_t with_extra(uint32_t e, uint32_t next, int bits)
{
    int n = e >> 8 & 15, all = e & 31;
    if (!(e & EXTRA) || all > bits)
        return e;
    return (e & 0x1ff0000) + ((next & ((1u << (all - n)) - 1)) << 16) + all;
}

// kind: 0 lengths of codes, 1 literals and lengths, 2 distances
static bool make_table(uint32_t *t, int bits, int room, const uint8_t *lens, int n, int kind)
{
    int count[16] = {0}, at[16], most = 15;
    uint16_t sorted[288];
    for (int i = 0; i < n; i++)
        count[lens[i]]++;
    count[0] = 0;
    while (most && !count[most])
        most--;
    int left = 1;
    for (int i = 1; i < 16; i++) {
        left = 2 * left - count[i];
        if (left < 0)
            return false;
    }
    if (left && (kind == 0 || most > 1))
        return false;
    at[1] = 0;
    for (int i = 1; i < 15; i++)
        at[i + 1] = at[i] + count[i];
    int symbols = at[15] + count[15];
    for (int i = 0; i < n; i++) {
        if (lens[i])
            sorted[at[lens[i]]++] = i;
    }
    for (int i = 0; i < 1 << bits; i++)
        t[i] = SPECIAL;
    uint32_t code = 0;          // the first bit read is the lowest one
    int used = 1 << bits, sub = 0, sub_bits = 0;
    int64_t sub_of = -1;
    for (int i = 0; i < symbols; i++) {
        int len = lens[sorted[i]];
        if (len <= bits) {
            uint32_t e = entry_of(sorted[i], len, kind);
            for (uint32_t k = code; k < 1u << bits; k += 1u << len)
                t[k] = with_extra(e, k >> len, bits);
        } else {
            uint32_t low = code & ((1u << bits) - 1);
            if (low != sub_of) {
                sub_bits = len - bits;
                for (int open = (1 << sub_bits) - count[len]; open > 0 && bits + sub_bits < most;) {
                    sub_bits++;
                    open = 2 * open - count[bits + sub_bits];
                }
                sub = used;
                sub_of = low;
                used += 1 << sub_bits;
                if (used > room)
                    return false;
                t[low] = SPECIAL | TABLE | (uint32_t) sub << 16 | bits << 8 | sub_bits;
                for (int k = sub; k < used; k++)
                    t[k] = SPECIAL;
            }
            uint32_t e = entry_of(sorted[i], len - bits, kind);
            for (uint32_t k = code >> bits; k < 1u << sub_bits; k += 1u << (len - bits))
                t[sub + k] = e;
        }
        count[len]--;
        uint32_t top = 1u << (len - 1);
        while (code & top)
            top >>= 1;
        code = top ? (code & (top - 1)) | top : 0;
    }
    return true;
}

static bool read_tables(struct bits *s, struct tables *t)
{
    static const uint8_t order[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
    };
    uint8_t lens[288 + 32] = {0}, first[19] = {0};
    uint32_t small[128];
    fill(s);
    int n_len = take(s, 5) + 257, n_dist = take(s, 5) + 1, n_first = take(s, 4) + 4;
    if (n_len > 286 || n_dist > 30)
        return false;
    for (int i = 0; i < n_first; i++) {
        fill(s);
        first[order[i]] = take(s, 3);
    }
    if (!make_table(small, 7, 128, first, 19, 0))
        return false;
    for (int i = 0; i < n_len + n_dist;) {
        if (!near_end(s))
            return false;
        fill(s);
        uint32_t e = small[s->buf & 127];
        if (e & SPECIAL)
            return false;
        drop(s, e & 31);
        int v = e >> 16, times = 1, what = v;
        if (v >= 16) {
            if (v == 16 && !i)
                return false;
            what = v == 16 ? lens[i - 1] : 0;
            times = v == 16 ? 3 + take(s, 2) : v == 17 ? 3 + take(s, 3) : 11 + take(s, 7);
        }
        if (i + times > n_len + n_dist)
            return false;
        memset(lens + i, what, times);
        i += times;
    }
    return lens[256] && make_table(t->len, LEN_BITS, LEN_ENTRIES, lens, n_len, 1) &&
           make_table(t->dist, DIST_BITS, DIST_ENTRIES, lens + n_len, n_dist, 2);
}

static bool fixed_tables(struct tables *t)
{
    uint8_t lens[288], dist[32];
    memset(lens, 8, 144);
    memset(lens + 144, 9, 112);
    memset(lens + 256, 7, 24);
    memset(lens + 280, 8, 8);
    memset(dist, 5, 32);
    return make_table(t->len, LEN_BITS, LEN_ENTRIES, lens, 288, 1) &&
           make_table(t->dist, DIST_BITS, DIST_ENTRIES, dist, 32, 2);
}

static inline void copy16(uint8_t *d, const uint8_t *s)
{
#ifdef BA_NEON
    vst1q_u8(d, vld1q_u8(s));
#else
    uint8_t v[16];
    memcpy(v, s, 16);
    memcpy(d, v, 16);
#endif
}

// 32 bytes at a time up to `end` or beyond it, always some. They must not overlap.
static inline void copy_far(uint8_t *d, const uint8_t *end, const uint8_t *from)
{
    do {
#if defined(BA_NEON) && defined(__arm__)
        // no compiler makes one instruction each of it
        __asm__("vld1.8 {d16-d19}, [%0]!\n\tvst1.8 {d16-d19}, [%1]!" : "+r"(from), "+r"(d) : :
                "d16", "d17", "d18", "d19", "memory");
#else
        copy16(d, from);
        copy16(d + 16, from + 16);
        d += 32;
        from += 32;
#endif
    } while (d < end);
}

struct out {
    uint8_t *buf, *at, *used, *stop;
    ba_unpacked use;
    void *ctx;
};

// Hands the text on and keeps what later matches and the reader still need.
static bool hand_on(struct out *o, bool last)
{
    o->used += o->use(o->ctx, (char *) o->used, o->at - o->used, last);
    o->stop = o->at + STEP;
    if (o->stop <= o->buf + ROOM)
        return true;
    size_t back = o->at - o->buf < WINDOW ? o->at - o->buf : WINDOW;
    size_t left = o->at - o->used;
    size_t keep = back > left ? back : left;
    if (keep > ROOM - WINDOW)
        return false;
    uint8_t *from = o->at - keep;
    memmove(o->buf, from, keep);
    o->used -= from - o->buf;
    o->at -= from - o->buf;
    o->stop = o->at + STEP;
    return true;
}

// Where the reading has to look at how much is left.
static const uint8_t *safe_end(const struct bits *s)
{
    return s->tail ? s->end + sizeof(word) : s->end - 32;
}

// The text overlaps itself: writes periods of it until they are long enough to copy 32
// bytes at once. Writes up to 47 bytes too many.
static __attribute__((noinline)) void copy_near(uint8_t *d, uint8_t *end, const uint8_t *from)
{
    size_t dist = d - from;
    while (d - from < 16) {
        for (size_t i = 0; i < dist; i++)
            d[i] = from[i];
        d += dist;
    }
    size_t back = 2 * (d - from);
    copy16(d, from);
    copy16(d + 16, from + 16);
    d += 32;
    if (d < end)
        copy_far(d, end, d - back);
}

enum result { BROKEN, NOT_DONE, DONE };

// When either the input or the room gets short.
static __attribute__((noinline)) bool go_on(struct bits *s, struct out *o, const uint8_t *in,
                                            uint8_t *d)
{
    s->in = in;
    o->at = d;
    return (d < o->stop || hand_on(o, false)) && near_end(s);
}

// A block up to its end, or until no distance can reach beyond the start any more if it
// is an early one.
static inline __attribute__((always_inline))
enum result run(struct bits *s, struct out *o, const struct tables *t, bool early)
{
    const uint8_t *in = s->in, *safe = safe_end(s);
    word bits = s->buf;
    uint32_t n = s->n, e;
    uint8_t *d = o->at, *stop = o->stop;
    enum result result = BROKEN;

// These are here and not in functions of their own to keep the state in registers.
#define FILL() do { \
        word v; \
        memcpy(&v, in, sizeof(v)); \
        bits |= v << n; \
        in += (WORD - 1 - n) >> 3; \
        n |= WORD - 8; \
    } while (0)
#define DROP(k) (bits >>= (k), n -= (k))
#define LOW(k) ((uint32_t) bits & ((1u << (k)) - 1))

    while (1) {
        if (in > safe || d >= stop) {
            if (!go_on(s, o, in, d))
                break;
            d = o->at;
            stop = o->stop;
            in = s->in;
            safe = safe_end(s);
            if (early && d - o->buf >= WINDOW) {
                result = NOT_DONE;
                break;
            }
        }
        FILL();
        e = t->len[LOW(LEN_BITS)];
        if (e & LITERAL) {
            // often several in a row
            DROP(e & 31);
            *d++ = e >> 16;
            e = t->len[LOW(LEN_BITS)];
            if (e & LITERAL) {
                DROP(e & 31);
                *d++ = e >> 16;
                continue;
            }
        }
        if (e & SPECIAL) {
            if (e & TABLE) {
                DROP(LEN_BITS);
                FILL();
                e = t->len[((e >> 16) & 0x7fff) + LOW(e & 31)];
            } else {
                FILL();
            }
            if (e & LITERAL) {
                DROP(e & 31);
                *d++ = e >> 16;
                continue;
            }
            if (e & END) {
                DROP(e & 31);
                result = DONE;
                break;
            }
            if (e & EXTRA)
                e += LOW(e & 31) >> (e >> 8 & 15) << 16;
            else if (e & SPECIAL)
                break;
        }
        DROP(e & 31);
        FILL();
        uint8_t *end = d + (e >> 16);
        e = t->dist[LOW(DIST_BITS)];
        if (e & SPECIAL) {
            if (!(e & TABLE))
                break;
            DROP(DIST_BITS);
            FILL();
            e = t->dist[((e >> 16) & 0x7fff) + LOW(e & 31)];
            if (e & SPECIAL)
                break;
        }
        DROP(e & 31);
        word rest = bits >> (e >> 8 & 31);
        size_t dist = (e >> 16) + (uint32_t) (bits - (rest << (e >> 8 & 31)));
        n -= e >> 8 & 31;
        bits = rest;
        if (early && dist > (size_t) (d - o->buf))
            break;
        if (dist < 32)
            copy_near(d, end, d - dist);
        else
            copy_far(d, end, d - dist);
        d = end;
    }
#undef FILL
#undef DROP
#undef LOW
    o->at = d;
    s->in = in;
    s->buf = bits;
    s->n = n;
    return result;
}

static enum result run_early(struct bits *s, struct out *o, const struct tables *t)
{
    return run(s, o, t, true);
}

static enum result run_late(struct bits *s, struct out *o, const struct tables *t)
{
    return run(s, o, t, false);
}

static bool run_block(struct bits *s, struct out *o, const struct tables *t)
{
    enum result r = NOT_DONE;
    if (o->at - o->buf < WINDOW)
        r = run_early(s, o, t);
    return (r == NOT_DONE ? run_late(s, o, t) : r) == DONE;
}

static bool stored_block(struct bits *s, struct out *o)
{
    drop(s, s->n & 7);
    s->in -= s->n >> 3;
    s->buf = s->n = 0;
    if (s->end - s->in < 4)
        return false;
    size_t len = s->in[0] | s->in[1] << 8;
    if ((len ^ 0xffff) != (size_t) (s->in[2] | s->in[3] << 8))
        return false;
    s->in += 4;
    if (len > (size_t) (s->end - s->in))
        return false;
    while (len) {
        size_t n = o->stop - o->at;
        if (o->at >= o->stop) {
            if (!hand_on(o, false))
                return false;
            continue;
        }
        n = n < len ? n : len;
        memcpy(o->at, s->in, n);
        o->at += n;
        s->in += n;
        len -= n;
    }
    return true;
}

bool ba_unpack(const uint8_t *data, size_t len, ba_unpacked use, void *ctx)
{
    if (len < 6 || (data[0] & 15) != 8 || (data[0] << 8 | data[1]) % 31 || data[1] & 32)
        return false;
    struct tables *t = malloc(sizeof(*t));
    uint8_t *buf = malloc(ROOM + SLACK);
    struct out o = {.buf = buf, .at = buf, .used = buf, .stop = buf + STEP,
                    .use = use, .ctx = ctx};
    struct bits s = {.in = data + 2, .end = data + len};
    bool ok = t && buf, last = false;
    while (ok && !last) {
        ok = near_end(&s);
        if (!ok)
            break;
        fill(&s);
        last = take(&s, 1);
        int type = take(&s, 2);
        ok = type == 0 ? stored_block(&s, &o) :
             type == 1 ? fixed_tables(t) && run_block(&s, &o, t) :
             type == 2 ? read_tables(&s, t) && run_block(&s, &o, t) : false;
    }
    // not beyond the end
    ok = ok && s.in - (s.n >> 3) <= s.end;
    ok = ok && (hand_on(&o, true), true);
    free(buf);
    free(t);
    return ok;
}
