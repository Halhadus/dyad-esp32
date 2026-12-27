/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_BENCH_GDMA_H
#define DYAD_BENCH_GDMA_H

static int has_sub(const char *hay, const char *ndl)
{
    for (; *hay; hay++) {
        const char *a = hay, *b = ndl;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

static int read_gdma_stats(uint32_t *timeouts, uint32_t *errors, uint32_t *sram, uint32_t *psram)
{
    char buf[512] = {0};
    int fd = dyad_open("/dev/gdma", DYAD_O_RDONLY, 0);
    if (fd < 0) return 0;
    long n = dyad_read(fd, buf, sizeof(buf) - 1);
    dyad_close(fd);
    if (n <= 0) return 0;

    const char *keys[] = { " timeouts=", " errors=" };
    uint32_t *values[] = { timeouts, errors };
    for (unsigned i = 0; i < 2; i++) {
        const char *p = buf;
        for (; *p; p++) {
            const char *key = keys[i];
            const char *q = p;
            while (*key && *q == *key) { q++; key++; }
            if (*key) continue;
            if (*q < '0' || *q > '9') return 0;
            *values[i] = 0;
            while (*q >= '0' && *q <= '9') *values[i] = *values[i] * 10u + (uint32_t)(*q++ - '0');
            break;
        }
        if (!*p) return 0;
    }
    *sram = has_sub(buf, "sram_ready=1");
    *psram = has_sub(buf, "psram_ready=1");
    return 1;
}

#endif
