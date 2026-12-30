#pragma once

// Hand-written NEON for 32 and 64-bit ARM. Every function here has a C twin
// in raster.c with the same results.

#if defined(__ARM_NEON) && !defined(BA_NO_NEON)
#define BA_NEON 1

#include <arm_neon.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NEON_INLINE static inline __attribute__((always_inline))

NEON_INLINE bool neon_zero(uint8x16_t v)
{
#ifdef __aarch64__
    return !vmaxvq_u8(v);
#else
    uint8x8_t d = vorr_u8(vget_low_u8(v), vget_high_u8(v));
    return !vget_lane_u64(vreinterpret_u64_u8(d), 0);
#endif
}

// All taps of a symmetric filter for 16 pixels at a time, n is a multiple of 16.
NEON_INLINE void neon_weigh(uint16_t *restrict d, const uint16_t *const *at,
                              const int16_t *w, int r, int n)
{
    int16x8_t mid = vdupq_n_s16(w[0]);
    for (int i = 0; i < n; i += 16) {
        const int16_t *c = (const int16_t *) at[0] + i;
        int16x8_t lo = vqrdmulhq_s16(vld1q_s16(c), mid);
        int16x8_t hi = vqrdmulhq_s16(vld1q_s16(c + 8), mid);
        for (int t = 1; t <= r; t++) {
            const int16_t *a = (const int16_t *) at[-t] + i, *b = (const int16_t *) at[t] + i;
            int16x4_t k = vld1_dup_s16(w + t);
            int16x8_t x = vaddq_s16(vld1q_s16(a), vld1q_s16(b));
            int16x8_t y = vaddq_s16(vld1q_s16(a + 8), vld1q_s16(b + 8));
            lo = vaddq_s16(lo, vqrdmulhq_lane_s16(x, k, 0));
            hi = vaddq_s16(hi, vqrdmulhq_lane_s16(y, k, 0));
        }
        vst1q_u16(d + i, vreinterpretq_u16_s16(lo));
        vst1q_u16(d + i + 8, vreinterpretq_u16_s16(hi));
    }
}

// n is a multiple of 16
NEON_INLINE void neon_narrow(uint8_t *restrict d, const uint16_t *restrict s, int n)
{
    for (int i = 0; i < n; i += 16)
        vst1q_u8(d + i, vcombine_u8(vqrshrn_n_u16(vld1q_u16(s + i), 6),
                                    vqrshrn_n_u16(vld1q_u16(s + i + 8), 6)));
}

NEON_INLINE bool neon_level32(const uint8_t *px)
{
    uint8x16_t a = vld1q_u8(px), b = vld1q_u8(px + 16), first = vld1q_dup_u8(px);
    return neon_zero(vorrq_u8(veorq_u8(a, first), veorq_u8(b, first)));
}

NEON_INLINE bool neon_same32(const uint8_t *a, const uint8_t *b)
{
    return neon_zero(vorrq_u8(veorq_u8(vld1q_u8(a), vld1q_u8(b)),
                              veorq_u8(vld1q_u8(a + 16), vld1q_u8(b + 16))));
}

// One line of a symmetric filter over bytes, whose weights add up to 256. The first
// tap is at `s`, the next ones `step` further each. n is a multiple of 16. Each two
// pixels at the same distance are averaged first, rounded up and down in turn, which
// halves the multiplications.
NEON_INLINE void neon_weigh8(uint8_t *restrict d, const uint8_t *restrict s, ptrdiff_t step,
                             const uint8_t *w, int r, int n)
{
    uint8x8_t k[5];
    k[0] = vdup_n_u8(w[0]);
    for (int t = 1; t <= r; t++)
        k[t] = vdup_n_u8(2 * w[t]);
    for (; n > 0; n -= 16, s += 16, d += 16) {
        const uint8_t *p = s;
        uint8x16_t v[9];
        for (int t = 0; t <= 2 * r; t++, p += step)
            v[t] = vld1q_u8(p);
        uint16x8_t lo = vmull_u8(vget_low_u8(v[r]), k[0]);
        uint16x8_t hi = vmull_u8(vget_high_u8(v[r]), k[0]);
        for (int t = 1; t <= r; t++) {
            uint8x16_t a = t & 1 ? vrhaddq_u8(v[r - t], v[r + t]) : vhaddq_u8(v[r - t], v[r + t]);
            lo = vmlal_u8(lo, vget_low_u8(a), k[t]);
            hi = vmlal_u8(hi, vget_high_u8(a), k[t]);
        }
        vst1q_u8(d, vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8)));
    }
}

NEON_INLINE uint8x8_t neon_any8(const uint8x16_t v[4])
{
    uint8x8_t a = vpmax_u8(vget_low_u8(v[0]), vget_high_u8(v[0]));
    uint8x8_t b = vpmax_u8(vget_low_u8(v[1]), vget_high_u8(v[1]));
    uint8x8_t c = vpmax_u8(vget_low_u8(v[2]), vget_high_u8(v[2]));
    uint8x8_t d = vpmax_u8(vget_low_u8(v[3]), vget_high_u8(v[3]));
    a = vpmax_u8(vpmax_u8(a, b), vpmax_u8(c, d));
    return vtst_u8(a, a);
}

// Eight cells of 8 pixels by `rows`: bit 0 if any pixel is below 255, bit 1 if any is above 0.
NEON_INLINE void neon_classify(uint8_t *cls, const uint8_t *px, ptrdiff_t stride, int rows)
{
    uint8x16_t any[4], all[4];
    for (int i = 0; i < 4; i++)
        any[i] = all[i] = vld1q_u8(px + 16 * i);
    for (int y = 1; y < rows; y++) {
        px += stride;
        for (int i = 0; i < 4; i++) {
            uint8x16_t v = vld1q_u8(px + 16 * i);
            any[i] = vorrq_u8(any[i], v);
            all[i] = vandq_u8(all[i], v);
        }
    }
    for (int i = 0; i < 4; i++)
        all[i] = vmvnq_u8(all[i]);
    vst1_u8(cls, vorr_u8(vand_u8(neon_any8(all), vdup_n_u8(1)),
                         vand_u8(neon_any8(any), vdup_n_u8(2))));
}

NEON_INLINE void neon_classify2(uint8_t *cls, const uint8_t *px, int stride, int rows)
{
    uint8x16_t any = vld1q_u8(px), all = any;
    for (int y = 1; y < rows; y++) {
        px += stride;
        uint8x16_t v = vld1q_u8(px);
        any = vorrq_u8(any, v);
        all = vandq_u8(all, v);
    }
    all = vmvnq_u8(all);
    uint8x8_t v = vpmax_u8(vpmax_u8(vget_low_u8(any), vget_high_u8(any)),
                           vpmax_u8(vget_low_u8(all), vget_high_u8(all)));
    v = vpmax_u8(v, v);     // any of both cells, then not all of both
    cls[0] = (vget_lane_u8(v, 0) ? 2 : 0) | (vget_lane_u8(v, 2) ? 1 : 0);
    cls[1] = (vget_lane_u8(v, 1) ? 2 : 0) | (vget_lane_u8(v, 3) ? 1 : 0);
}

// Sums up 16 cells into coverage and clears them.
NEON_INLINE void neon_resolve(uint8_t *restrict d, float *restrict acc, float32x4_t *sum)
{
    const float32x4_t zero = vdupq_n_f32(0), one = vdupq_n_f32(1), half = vdupq_n_f32(0.5f);
    float32x4_t s = *sum;
    uint16x4_t out[4];
    for (int i = 0; i < 4; i++) {
        float32x4_t v = vld1q_f32(acc + 4 * i);
        vst1q_f32(acc + 4 * i, zero);
        v = vaddq_f32(v, vextq_f32(zero, v, 3));
        v = vaddq_f32(v, vextq_f32(zero, v, 2));
        v = vaddq_f32(v, s);
        s = vdupq_lane_f32(vget_high_f32(v), 1);
        v = vminq_f32(vabsq_f32(v), one);
        out[i] = vmovn_u32(vcvtq_u32_f32(vmlaq_n_f32(half, v, 255)));
    }
    *sum = s;
    vst1q_u8(d, vcombine_u8(vmovn_u16(vcombine_u16(out[0], out[1])),
                            vmovn_u16(vcombine_u16(out[2], out[3]))));
}

// d = 3 * near + far, n is a multiple of 16
NEON_INLINE void neon_mix_rows(uint16_t *restrict d, const uint8_t *near, const uint8_t *far, int n)
{
    const uint8x8_t three = vdup_n_u8(3);
    for (int i = 0; i < n; i += 16) {
        uint8x16_t a = vld1q_u8(near + i), b = vld1q_u8(far + i);
        vst1q_u16(d + i, vaddw_u8(vmull_u8(vget_low_u8(a), three), vget_low_u8(b)));
        vst1q_u16(d + i + 8, vaddw_u8(vmull_u8(vget_high_u8(a), three), vget_high_u8(b)));
    }
}

// Two pixels for each of s[0] to s[n - 1], n is a multiple of 8.
NEON_INLINE void neon_double(uint8_t *restrict d, const uint16_t *restrict s, int n)
{
    for (int i = 0; i < n; i += 8) {
        uint16x8_t c = vld1q_u16(s + i), three = vdupq_n_u16(3);
        uint8x8x2_t v = {{vrshrn_n_u16(vmlaq_u16(vld1q_u16(s + i - 1), c, three), 4),
                          vrshrn_n_u16(vmlaq_u16(vld1q_u16(s + i + 1), c, three), 4)}};
        vst2_u8(d + 2 * i, v);
    }
}

NEON_INLINE void neon_store32(uint8_t *d, uint8x16x2_t v)
{
#if defined(__aarch64__)
    vst1q_u8_x2(d, v);
#elif defined(__clang__)
    vst1q_u8(d, v.val[0]);
    vst1q_u8(d + 16, v.val[1]);
#else
    // older GCC has no intrinsic for it on 32-bit ARM
    __asm__("vst1.8 %h1, [%2]" : "=m" (*(uint8_t (*)[32]) d) : "w" (v), "r" (d));
#endif
}

// n is a multiple of 8
NEON_INLINE void neon_fill(uint8_t *d, uint8_t level, int n)
{
    uint8x16_t v = vdupq_n_u8(level);
    uint8x16x2_t two = {{v, v}};
    for (; n >= 64; n -= 64, d += 64) {
        neon_store32(d, two);
        neon_store32(d + 32, two);
    }
    if (n & 32) {
        neon_store32(d, two);
        d += 32;
    }
    if (n & 16) {
        vst1q_u8(d, v);
        d += 16;
    }
    if (n & 8)
        vst1_u8(d, vget_low_u8(v));
}

NEON_INLINE uint8x16_t neon_any4(const uint8x16_t v[4])
{
    uint8x8_t half[4];
    for (int i = 0; i < 4; i++)
        half[i] = vpmax_u8(vget_low_u8(v[i]), vget_high_u8(v[i]));
    uint8x16_t a = vcombine_u8(vpmax_u8(half[0], half[1]), vpmax_u8(half[2], half[3]));
    return vtstq_u8(a, a);
}

// What 16 groups of 4 pixels hold: 1 blank, 2 full, 3 other. `any` and `all` are the
// pixels of three rows joined; the pixel before and the one after a group count too.
NEON_INLINE void neon_groups(uint8_t *cls, const uint8_t *any, const uint8_t *all)
{
    uint8x16_t hi[4], lo[4];
    for (int i = 0; i < 4; i++) {
        hi[i] = vorrq_u8(vld1q_u8(any + 16 * i - 1), vld1q_u8(any + 16 * i + 1));
        lo[i] = vmvnq_u8(vandq_u8(vld1q_u8(all + 16 * i - 1), vld1q_u8(all + 16 * i + 1)));
    }
    // the middle ones of a group are in both loads, its ends in one each
    vst1q_u8(cls, vorrq_u8(vandq_u8(neon_any4(lo), vdupq_n_u8(1)),
                           vandq_u8(neon_any4(hi), vdupq_n_u8(2))));
}

NEON_INLINE void neon_join(uint8_t *restrict any, uint8_t *restrict all, const uint8_t *a,
                           const uint8_t *b, const uint8_t *c, int n)
{
    for (int i = 0; i < n; i += 16) {
        uint8x16_t x = vld1q_u8(a + i), y = vld1q_u8(b + i), z = vld1q_u8(c + i);
        vst1q_u8(any + i, vorrq_u8(vorrq_u8(x, y), z));
        vst1q_u8(all + i, vandq_u8(vandq_u8(x, y), z));
    }
}

NEON_INLINE void neon_join_block(uint8_t *any, uint8_t *all, const uint8_t *px, int stride,
                                 int rows)
{
    uint8x16_t o = vdupq_n_u8(0), n = vdupq_n_u8(255);
    for (int k = 0; k < rows; k++, px += stride) {
        uint8x16_t v = vld1q_u8(px);
        o = vorrq_u8(o, v);
        n = vandq_u8(n, v);
    }
    vst1q_u8(any, o);
    vst1q_u8(all, n);
}

// Four pixels for each of s[0] to s[n - 1], n is a multiple of 8.
NEON_INLINE void neon_quad(uint8_t *restrict d, const uint8_t *near, const uint8_t *far,
                           int near_part, int n)
{
    const uint8x8_t wn = vdup_n_u8(near_part), wf = vdup_n_u8(8 - near_part);
    uint16x8_t was = vmlal_u8(vmull_u8(vld1_u8(near - 8), wn), vld1_u8(far - 8), wf);
    uint16x8_t now = vmlal_u8(vmull_u8(vld1_u8(near), wn), vld1_u8(far), wf);
    for (int i = 0; i < n; i += 8, d += 32) {
        uint16x8_t next = vmlal_u8(vmull_u8(vld1_u8(near + i + 8), wn), vld1_u8(far + i + 8), wf);
        uint16x8_t left = vextq_u16(was, now, 7), right = vextq_u16(now, next, 1);
        uint16x8_t seven = vsubq_u16(vshlq_n_u16(now, 3), now);
        uint16x8_t five = vaddq_u16(vshlq_n_u16(now, 2), now);
        const uint16x8_t three = vdupq_n_u16(3);
        uint8x8x4_t v = {{vrshrn_n_u16(vmlaq_u16(five, left, three), 6),
                          vrshrn_n_u16(vaddq_u16(seven, left), 6),
                          vrshrn_n_u16(vaddq_u16(seven, right), 6),
                          vrshrn_n_u16(vmlaq_u16(five, right, three), 6)}};
        vst4_u8(d, v);
        was = now;
        now = next;
    }
}

// The same with two pixels for each.
NEON_INLINE void neon_twice(uint8_t *restrict d, const uint8_t *near, const uint8_t *far, int n)
{
    const uint8x8_t wn = vdup_n_u8(3);
    uint16x8_t was = vaddw_u8(vmull_u8(vld1_u8(near - 8), wn), vld1_u8(far - 8));
    uint16x8_t now = vaddw_u8(vmull_u8(vld1_u8(near), wn), vld1_u8(far));
    for (int i = 0; i < n; i += 8, d += 16) {
        uint16x8_t next = vaddw_u8(vmull_u8(vld1_u8(near + i + 8), wn), vld1_u8(far + i + 8));
        uint16x8_t three = vaddq_u16(now, vshlq_n_u16(now, 1));
        uint8x8x2_t v = {{vrshrn_n_u16(vaddq_u16(three, vextq_u16(was, now, 7)), 4),
                          vrshrn_n_u16(vaddq_u16(three, vextq_u16(now, next, 1)), 4)}};
        vst2_u8(d, v);
        was = now;
        now = next;
    }
}

// Of 16x16 pixels: 0 if all are 0, 1 if they are 255, 2 otherwise.
NEON_INLINE uint8_t neon_block_class(const uint8_t *px, int stride)
{
    uint8x16_t o = vld1q_u8(px), n = o;
    for (int y = 1; y < 16; y++) {
        uint8x16_t v = vld1q_u8(px += stride);
        o = vorrq_u8(o, v);
        n = vandq_u8(n, v);
        if (y % 4 == 3) {
            uint8x8_t any = vorr_u8(vget_low_u8(o), vget_high_u8(o));
            uint8x8_t all = vand_u8(vget_low_u8(n), vget_high_u8(n));
            if (vget_lane_u64(vreinterpret_u64_u8(any), 0) &&
                ~vget_lane_u64(vreinterpret_u64_u8(all), 0))
                return 2;
        }
    }
    return vgetq_lane_u8(o, 0) != 0;
}

// d = a * (b ^ flip), of n pixels as many as come in eights.
NEON_INLINE int neon_mul(uint8_t *d, const uint8_t *a, const uint8_t *b, int n, uint8_t flip)
{
    const uint8x16_t f = vdupq_n_u8(flip);
    const uint16x8_t up = vdupq_n_u16(255);
    int i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t x = vld1q_u8(a + i), y = veorq_u8(vld1q_u8(b + i), f);
        uint8x8_t low = vaddhn_u16(vmull_u8(vget_low_u8(x), vget_low_u8(y)), up);
        uint8x8_t high = vaddhn_u16(vmull_u8(vget_high_u8(x), vget_high_u8(y)), up);
        vst1q_u8(d + i, vcombine_u8(low, high));
    }
    for (; i + 8 <= n; i += 8) {
        uint8x8_t y = veor_u8(vld1_u8(b + i), vget_low_u8(f));
        vst1_u8(d + i, vaddhn_u16(vmull_u8(vld1_u8(a + i), y), up));
    }
    return i;
}

#endif
