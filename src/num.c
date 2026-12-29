#include <pthread.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>

#include "num.h"

static const double pow10_tab[] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
};

static double scale10(double v, int exp)
{
    int mag = abs(exp);
    if (mag > 511)
        mag = 511;
    while (mag > 0) {
        int step = mag > 22 ? 22 : mag;
        v = exp < 0 ? v / pow10_tab[step] : v * pow10_tab[step];
        mag -= step;
    }
    return v;
}

double ba_strtod(const char *s, const char **end)
{
    const char *p = s;
    double quick;
    if (ba_short_num(&p, &quick)) {
        if (end)
            *end = p;
        return quick;
    }
    while (*p == ' ' || (*p >= '\t' && *p <= '\r'))
        p++;

    bool neg = *p == '-';
    if (*p == '-' || *p == '+')
        p++;

    uint64_t mant = 0;
    int kept = 0, exp = 0;
    bool any = false, frac = false;
    for (;; p++) {
        if (*p == '.' && !frac) {
            frac = true;
            continue;
        }
        if (*p < '0' || *p > '9')
            break;
        any = true;
        if (kept < 18) {
            mant = mant * 10 + (*p - '0');
            kept += mant != 0;
            exp -= frac;
        } else {
            exp += !frac;
        }
    }
    if (!any) {
        if (end)
            *end = s;
        return 0;
    }

    if (*p == 'e' || *p == 'E') {
        const char *q = p + 1;
        bool eneg = *q == '-';
        if (*q == '-' || *q == '+')
            q++;
        if (*q >= '0' && *q <= '9') {
            int e = 0;
            for (; *q >= '0' && *q <= '9'; q++)
                e = e < 10000 ? e * 10 + (*q - '0') : e;
            exp += eneg ? -e : e;
            p = q;
        }
    }

    if (end)
        *end = p;
    double v = mant ? scale10(mant, exp) : 0;
    return neg ? -v : v;
}

int32_t ba_strtoi32(const char *s, int base)
{
    while (*s == ' ' || (*s >= '\t' && *s <= '\r'))
        s++;
    bool neg = *s == '-';
    if (*s == '-' || *s == '+')
        s++;
    if (base == 16 && s[0] == '0' && (s[1] | 32) == 'x')
        s += 2;
    int64_t v = 0;
    for (;; s++) {
        int digit = *s >= '0' && *s <= '9' ? *s - '0' :
                    (*s | 32) >= 'a' && (*s | 32) <= 'f' ? (*s | 32) - 'a' + 10 : 16;
        if (digit >= base)
            break;
        if (v <= INT32_MAX)
            v = v * base + digit;
    }
    if (neg)
        v = -v;
    return v < INT32_MIN ? INT32_MIN : v > INT32_MAX ? INT32_MAX : v;
}

int32_t ba_dtoi32(double v)
{
    if (isnan(v) || v <= INT32_MIN || v >= INT32_MAX + 1LL)
        return INT32_MIN;
    return v;
}

#define SIGMAS 1024

static double sigmas[SIGMAS];

static void fill_sigmas(void)
{
    for (int i = 0; i < SIGMAS; i++)
        sigmas[i] = expm1(i / 256.0) * 32;
}

void ba_sigma_init(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, fill_sigmas);
}

double ba_sigma(int step)
{
    return step >= 0 && step < SIGMAS ? sigmas[step] : expm1(step / 256.0) * 32;
}
