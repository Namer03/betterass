#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

double ba_strtod(const char *s, const char **end);
int32_t ba_strtoi32(const char *s, int base);
int32_t ba_dtoi32(double v);

// Blurs come in steps, each a little stronger than the one before.
void ba_sigma_init(void);
double ba_sigma(int step);

// The C library's rounding is a call on 32-bit ARM, for one or two instructions.
#if defined(__arm__) && defined(__ARM_FP) && (__ARM_FP & 8)
static inline long ba_lrint(double v)
{
    float bits;
    int32_t i;
    __asm__("vcvtr.s32.f64 %0, %P1" : "=t"(bits) : "w"(v));
    memcpy(&i, &bits, sizeof(i));
    return i;
}

static inline double ba_floor(double v)
{
    if (!(fabs(v) < 1e9))
        return floor(v);
    double down = (int32_t) v;
    return down > v ? down - 1 : down;
}
#else
#define ba_lrint lrint
#define ba_floor floor
#endif

static inline const char *ba_skip_ws(const char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

// Reads a number of up to 9 digits without an exponent, which nearly all are.
static inline bool ba_short_num(const char **s, double *v)
{
    static const double places[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9};
    const char *p = *s;
    while (*p == ' ')
        p++;
    bool neg = *p == '-';
    p += neg;
    const char *first = p;
    uint32_t n = 0, d;
    while ((d = (uint32_t) (uint8_t) *p - '0') < 10) {
        n = n * 10 + d;
        p++;
    }
    int digits = p - first, after = 0;
    if (!digits)
        return false;
    if (*p == '.') {
        const char *dot = ++p;
        while ((d = (uint32_t) (uint8_t) *p - '0') < 10) {
            n = n * 10 + d;
            p++;
        }
        after = p - dot;
    }
    if (digits + after > 9 || (*p | 32) == 'e')
        return false;
    double r = after ? n / places[after] : n;
    *v = neg ? -r : r;
    *s = p;
    return true;
}
