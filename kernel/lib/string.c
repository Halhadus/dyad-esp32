/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <limits.h>

typedef uint32_t alias_word __attribute__((may_alias));

static inline void copy_forward(void *d, const void *s, size_t n)
{
    uint8_t *dp = d;
    const uint8_t *sp = s;
    if (n >= 16 && (((uintptr_t)dp | (uintptr_t)sp) & 3u) == 0) {
        alias_word *dw = (alias_word *)dp;
        const alias_word *sw = (const alias_word *)sp;
        size_t w = n >> 2;
        while (w--) *dw++ = *sw++;
        dp = (uint8_t *)dw;
        sp = (const uint8_t *)sw;
        n &= 3u;
    }
    while (n--) *dp++ = *sp++;
}

void *memcpy(void *d, const void *s, size_t n)
{
    copy_forward(d, s, n);
    return d;
}

void *memmove(void *d, const void *s, size_t n)
{
    uint8_t *dp = d;
    const uint8_t *sp = s;
    if ((uintptr_t)dp < (uintptr_t)sp) {
        copy_forward(d, s, n);
    } else if ((uintptr_t)dp > (uintptr_t)sp) {
        dp += n; sp += n;
        if (n >= 16 && (((uintptr_t)dp | (uintptr_t)sp) & 3u) == 0) {
            alias_word *dw = (alias_word *)dp;
            const alias_word *sw = (const alias_word *)sp;
            size_t w = n >> 2;
            while (w--) *--dw = *--sw;
            dp = (uint8_t *)dw;
            sp = (const uint8_t *)sw;
            n &= 3u;
        }
        while (n--) *--dp = *--sp;
    }
    return d;
}

void *memset(void *d, int c, size_t n)
{
    uint8_t *dp = d;
    uint8_t v = (uint8_t)c;
    if (n >= 16 && ((uintptr_t)dp & 3u) == 0) {
        uint32_t wv = (uint32_t)v * 0x01010101u;
        alias_word *dw = (alias_word *)dp;
        size_t w = n >> 2;
        while (w--) *dw++ = wv;
        dp = (uint8_t *)dw;
        n &= 3u;
    }
    while (n--) *dp++ = v;
    return d;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    if (n >= 16 && (((uintptr_t)x | (uintptr_t)y) & 3u) == 0) {
        const alias_word *xw = (const alias_word *)x;
        const alias_word *yw = (const alias_word *)y;
        while (n >= 4 && *xw == *yw) { xw++; yw++; n -= 4; }
        x = (const uint8_t *)xw;
        y = (const uint8_t *)yw;
    }
    while (n--) {
        if (*x != *y) return (int)*x - (int)*y;
        x++; y++;
    }
    return 0;
}

void explicit_bzero(void *p, size_t n)
{
    volatile uint8_t *vp = p;
    while (n--) *vp++ = 0;
}

size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

size_t strnlen(const char *s, size_t max)
{
    size_t n = 0;
    while (n < max && s[n]) n++;
    return n;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) { a++; b++; n--; }
    return n ? ((unsigned char)*a - (unsigned char)*b) : 0;
}

char *strchr(const char *s, int c)
{
    while (*s) {
        if (*s == (char)c) return (char *)s;
        s++;
    }
    return ((char)c == 0) ? (char *)s : NULL;
}

char *strrchr(const char *s, int c)
{
    const char *last = NULL;
    do {
        if (*s == (char)c) last = s;
    } while (*s++);
    return (char *)last;
}

size_t strlcpy(char *d, const char *s, size_t n)
{
    size_t len = strlen(s);
    if (n) {
        size_t cp = (len >= n) ? n - 1 : len;
        memcpy(d, s, cp);
        d[cp] = '\0';
    }
    return len;
}

size_t strlcat(char *d, const char *s, size_t n)
{
    size_t dl = strnlen(d, n);
    size_t sl = strlen(s);
    if (dl < n)
        strlcpy(d + dl, s, n - dl);
    return dl + sl;
}

char *strdup_k(const char *s)
{
    size_t len = strlen(s) + 1;
    char *p = kmalloc(len, MEM_KERNEL);
    if (p) memcpy(p, s, len);
    return p;
}

static int digit_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return -1;
}

static const char *skip_numeric_space(const char *s)
{
    while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++;
    return s;
}

static unsigned long read_magnitude(const char **input, int base, unsigned long limit, bool *overflow)
{
    const char *s = *input;
    if (base < 0 || base == 1 || base > 36) return 0;
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        int d = digit_val(s[2]);
        if (d >= 0 && d < 16) {
            base = 16;
            s += 2;
        }
    }
    if (!base) base = s[0] == '0' ? 8 : 10;
    unsigned long value = 0;
    unsigned long cutoff = limit / (unsigned long)base;
    unsigned long cutlim = limit % (unsigned long)base;
    const char *digits = s;
    int d;
    while ((d = digit_val(*s)) >= 0 && d < base) {
        if (value > cutoff || (value == cutoff && (unsigned long)d > cutlim)) {
            *overflow = true;
        } else if (!*overflow) {
            value = value * (unsigned long)base + (unsigned long)d;
        }
        s++;
    }
    if (s != digits) *input = s;
    return *overflow ? limit : value;
}

unsigned long strtoul(const char *s, char **end, int base)
{
    const char *p = skip_numeric_space(s);
    bool neg = *p == '-';
    if (neg || *p == '+') p++;
    const char *digits = p;
    bool overflow = false;
    unsigned long v = read_magnitude(&p, base, ULONG_MAX, &overflow);
    if (end) *end = (char *)(p == digits ? s : p);
    return neg && !overflow ? 0UL - v : v;
}

long strtol(const char *s, char **end, int base)
{
    const char *p = skip_numeric_space(s);
    bool neg = *p == '-';
    if (neg || *p == '+') p++;
    const char *digits = p;
    bool overflow = false;
    unsigned long limit = (unsigned long)LONG_MAX + neg;
    unsigned long v = read_magnitude(&p, base, limit, &overflow);
    if (end) *end = (char *)(p == digits ? s : p);
    if (!neg) return (long)v;
    return v == limit ? LONG_MIN : -(long)v;
}

char *strcpy(char *d, const char *s)
{
    char *r = d;
    while ((*d++ = *s++) != '\0') { }
    return r;
}

size_t strspn(const char *s, const char *accept)
{
    size_t n = 0;
    while (s[n] && strchr(accept, s[n])) n++;
    return n;
}

size_t strcspn(const char *s, const char *reject)
{
    size_t n = 0;
    while (s[n] && !strchr(reject, s[n])) n++;
    return n;
}
