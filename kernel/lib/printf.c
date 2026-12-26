/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>

static void put_ch(char **out, char *end, size_t *tot, char c)
{
    if (*out != end) *(*out)++ = c;
    (*tot)++;
}

static void put_uint(char **out, char *end, size_t *tot, uint64_t v, int base,
                     int width, int precision, char pad, bool upper, bool left, bool neg)
{
    const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char buf[24];
    int n = 0;
    if (v == 0) {
        if (precision != 0) buf[n++] = '0';
    } else if (base == 16) {
        while (v) { buf[n++] = digs[v & 0xfu]; v >>= 4; }
    } else if (base == 8) {
        while (v) { buf[n++] = digs[v & 0x7u]; v >>= 3; }
    } else {
        while (v) { buf[n++] = digs[v % 10u]; v /= 10u; }
    }
    int zeros = (precision > n) ? (precision - n) : 0;
    if (precision >= 0) pad = ' ';
    size_t total = (size_t)n + (size_t)zeros + (neg ? 1u : 0u);
    if (!left && pad == ' ') {
        for (size_t i = total; i < (size_t)width; i++) put_ch(out, end, tot, ' ');
    }
    if (neg) put_ch(out, end, tot, '-');
    if (!left && pad == '0') {
        for (size_t i = total; i < (size_t)width; i++) put_ch(out, end, tot, '0');
    }
    for (int i = 0; i < zeros; i++) put_ch(out, end, tot, '0');
    while (n--) put_ch(out, end, tot, buf[n]);
    if (left) {
        for (size_t i = total; i < (size_t)width; i++) put_ch(out, end, tot, ' ');
    }
}

int vsnprintf(char *b, size_t n, const char *fmt, va_list ap)
{
    char *out = b;
    char *end = n ? (b + n - 1) : b;
    size_t tot = 0;

    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { put_ch(&out, end, &tot, *p); continue; }
        p++;
        bool left = false;
        char pad = ' ';
        while (*p == '-' || *p == '0') {
            if (*p == '-') left = true;
            else if (!left) pad = '0';
            p++;
        }
        int width = 0;
        while (*p >= '0' && *p <= '9') { width = MIN(1000000, width * 10 + (*p - '0')); p++; }
        int precision = -1;
        if (*p == '.') {
            p++;
            if (*p == '*') { precision = va_arg(ap, int); p++; }
            else { precision = 0; while (*p >= '0' && *p <= '9') { precision = MIN(1000000, precision * 10 + (*p - '0')); p++; } }
        }
        int lmod = 0;
        if (*p == 'z') { lmod = 4; p++; }
        else while (*p == 'l') { if (lmod < 2) lmod++; p++; }
        if (!*p) break;
        switch (*p) {
        case 'c': put_ch(&out, end, &tot, (char)va_arg(ap, int)); break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int slen = 0;
            while (precision != slen && s[slen]) slen++;
            if (!left) {
                for (int i = slen; i < width; i++) put_ch(&out, end, &tot, ' ');
            }
            for (int i = 0; i < slen; i++) put_ch(&out, end, &tot, s[i]);
            if (left) {
                for (int i = slen; i < width; i++) put_ch(&out, end, &tot, ' ');
            }
            break;
        }
        case 'd': case 'i': {
            int64_t v = lmod == 4 ? va_arg(ap, ptrdiff_t) : lmod >= 2 ? va_arg(ap, long long) : lmod == 1 ? va_arg(ap, long) : va_arg(ap, int);
            bool neg = v < 0;
            uint64_t mag = neg ? (0u - (uint64_t)v) : (uint64_t)v;
            put_uint(&out, end, &tot, mag, 10, width, precision, pad, false, left, neg);
            break;
        }
        case 'u': {
            uint64_t v = lmod == 4 ? va_arg(ap, size_t) : lmod >= 2 ? va_arg(ap, unsigned long long) : lmod == 1 ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int);
            put_uint(&out, end, &tot, v, 10, width, precision, pad, false, left, false);
            break;
        }
        case 'o': {
            uint64_t v = lmod == 4 ? va_arg(ap, size_t) : lmod >= 2 ? va_arg(ap, unsigned long long) : lmod == 1 ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int);
            put_uint(&out, end, &tot, v, 8, width, precision, pad, false, left, false);
            break;
        }
        case 'x': case 'X': {
            uint64_t v = lmod == 4 ? va_arg(ap, size_t) : lmod >= 2 ? va_arg(ap, unsigned long long) : lmod == 1 ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int);
            put_uint(&out, end, &tot, v, 16, width, precision, pad, *p == 'X', left, false);
            break;
        }
        case 'p': {
            put_ch(&out, end, &tot, '0');
            put_ch(&out, end, &tot, 'x');
            put_uint(&out, end, &tot, (uintptr_t)va_arg(ap, void *), 16, 8, -1, '0', false, false, false);
            break;
        }
        case '%': put_ch(&out, end, &tot, '%'); break;
        default: put_ch(&out, end, &tot, '%'); put_ch(&out, end, &tot, *p); break;
        }
    }
    if (n) *out = '\0';
    return (int)tot;
}

int snprintf(char *b, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(b, n, fmt, ap);
    va_end(ap);
    return r;
}
