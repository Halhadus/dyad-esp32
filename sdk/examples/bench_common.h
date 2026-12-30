/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_BENCH_COMMON_H
#define DYAD_BENCH_COMMON_H
#include <dyad/app.h>

static int eq(const uint8_t *a, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

static char *put_s(char *p, const char *end, const char *s)
{
    while (*s && p < end) *p++ = *s++;
    return p;
}

static char *put_u(char *p, const char *end, uint32_t v)
{
    char tmp[12];
    int n = 0;
    do { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v && n < 12);
    while (n > 0 && p < end) *p++ = tmp[--n];
    return p;
}

static void log_kv(const char *name, int ok, const char *k1, uint32_t v1,
                   const char *k2, uint32_t v2)
{
    char buf[96];
    char *p = buf, *end = buf + sizeof(buf) - 1;
    p = put_s(p, end, ok ? "PASS " : "FAIL ");
    p = put_s(p, end, name);
    if (k1) { p = put_s(p, end, " "); p = put_s(p, end, k1); p = put_s(p, end, "="); p = put_u(p, end, v1); }
    if (k2) { p = put_s(p, end, " "); p = put_s(p, end, k2); p = put_s(p, end, "="); p = put_u(p, end, v2); }
    *p = '\0';
    dyad_klog(ok ? DYAD_LOG_INFO : DYAD_LOG_ERR, buf);
}

#endif
