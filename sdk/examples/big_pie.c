/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Exercises split-bus PIE execution across >128 KiB of real executable code,
 * initialized .data, zero-initialized .bss, .rodata strings, function pointers,
 * and a multi-case switch jump table.
 */
#include <dyad/app.h>
#include <stdint.h>

typedef uint32_t (*block_fn_t)(uint32_t x);
#ifndef BIG_PIE_STEPS
#define BIG_PIE_STEPS 2560
#endif
#define STR_IMPL(x) #x
#define STR(x) STR_IMPL(x)

#define BIG_STEP(acc, k) \
    do { (acc) = ((acc) ^ ((acc) << 5) ^ ((acc) >> 3)) + (uint32_t)(k) * 0x9e3779b1u; } while (0)

#define DEFINE_BLOCK(N) \
    __attribute__((noinline, aligned(4))) \
    static uint32_t block_##N(uint32_t x) { \
        uint32_t a = x ^ (0x13579bdfu + (uint32_t)(N) * 0x10203u); \
        /* Real instruction payload (~5 KiB per block -> >160 KiB total .text). */ \
        __asm__ volatile( \
            ".rept " STR(BIG_PIE_STEPS) "\n" \
            "addi %0, %0, 1\n" \
            ".endr\n" \
            : "+r"(a) \
        ); \
        BIG_STEP(a, (N) + 1); \
        return a; \
    }

DEFINE_BLOCK(0)  DEFINE_BLOCK(1)  DEFINE_BLOCK(2)  DEFINE_BLOCK(3)
DEFINE_BLOCK(4)  DEFINE_BLOCK(5)  DEFINE_BLOCK(6)  DEFINE_BLOCK(7)
DEFINE_BLOCK(8)  DEFINE_BLOCK(9)  DEFINE_BLOCK(10) DEFINE_BLOCK(11)
DEFINE_BLOCK(12) DEFINE_BLOCK(13) DEFINE_BLOCK(14) DEFINE_BLOCK(15)
DEFINE_BLOCK(16) DEFINE_BLOCK(17) DEFINE_BLOCK(18) DEFINE_BLOCK(19)
DEFINE_BLOCK(20) DEFINE_BLOCK(21) DEFINE_BLOCK(22) DEFINE_BLOCK(23)
DEFINE_BLOCK(24) DEFINE_BLOCK(25) DEFINE_BLOCK(26) DEFINE_BLOCK(27)
DEFINE_BLOCK(28) DEFINE_BLOCK(29) DEFINE_BLOCK(30) DEFINE_BLOCK(31)

static const block_fn_t g_blocks[32] = {
    block_0,  block_1,  block_2,  block_3,  block_4,  block_5,  block_6,  block_7,
    block_8,  block_9,  block_10, block_11, block_12, block_13, block_14, block_15,
    block_16, block_17, block_18, block_19, block_20, block_21, block_22, block_23,
    block_24, block_25, block_26, block_27, block_28, block_29, block_30, block_31,
};

static const char *const g_labels[4] = { "alpha", "beta", "gamma", "delta" };

static volatile uint32_t g_init_data[4096] = {
    0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff00u,
};
static volatile uint32_t g_zero_bss[4096];

static uint32_t switch_mix(uint32_t sel, uint32_t x)
{
    switch (sel & 7u) {
    case 0: return x + 17u;
    case 1: return x ^ 0x55aa55aau;
    case 2: return x * 3u + 5u;
    case 3: return (x << 3) | (x >> 29);
    case 4: return x + 0x12345678u;
    case 5: return ~x;
    case 6: return x - 99u;
    default: return x ^ (x >> 7);
    }
}

int main(void)
{
    if (g_init_data[0] != 0x11223344u || g_init_data[3] != 0xddeeff00u)
        return 1;
    for (unsigned i = 0; i < 4096u; i++) {
        if (g_zero_bss[i] != 0u) return 2;
        g_zero_bss[i] = i ^ 0xa5a5a5a5u;
    }

    uint32_t acc = 0x2468ace0u;
    for (unsigned i = 0; i < 32u; i++) {
        acc = g_blocks[i](acc);
        acc = switch_mix(i, acc);
    }
    if (g_labels[2][0] != 'g') return 3;
    if (g_zero_bss[4095] != (4095u ^ 0xa5a5a5a5u)) return 4;
    uint32_t expected = 0x2468ace0u;
    for (unsigned i = 0; i < 32u; i++) {
        expected ^= 0x13579bdfu + i * 0x10203u;
        expected += BIG_PIE_STEPS;
        BIG_STEP(expected, i + 1u);
        expected = switch_mix(i, expected);
    }
    if (acc != expected) return 5;
    /* The explicit PSRAM mapping must have usable data throughout its extent. */
    volatile uint32_t *mem = dyad_mmap(128u * 1024u, DYAD_MAP_ANON | DYAD_MAP_PRIVATE | DYAD_MAP_PSRAM);
    if ((intptr_t)mem < 0 || !mem) return 7;
    int fd = dyad_open("/bin/big_pie.elf", DYAD_O_RDONLY, 0);
    if (fd < 0) return 10;
    long got = dyad_read(fd, (void *)mem, 128u * 1024u);
    if (dyad_close(fd) < 0 || got != 128u * 1024u || mem[0] != 0x464c457fu) return 11;
    mem[0] = 0x12345678u; mem[32767] = 0xabcdef01u;
    if (mem[0] != 0x12345678u || mem[32767] != 0xabcdef01u) return 8;
    if (dyad_munmap((void *)mem, 128u * 1024u) < 0) return 9;
    if (dyad_klog(DYAD_LOG_INFO, "big_pie: >128 KiB split-bus PIE OK") < 0) return 6;
    return 0;
}
