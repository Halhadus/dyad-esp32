/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>
#include <stdint.h>

/* Real XIP instruction stream plus read-only data, initialized RAM and BSS. */
static volatile uint32_t initialized = 0x12345678u;
static volatile uint32_t state[1024];
static const char message[] = "flash XIP: code, rodata, data and BSS OK";
#define BLOCK(N) \
    __attribute__((noinline)) static uint32_t block_##N(uint32_t x) { \
        __asm__ volatile(".rept 4096\naddi %0, %0, 1\n.endr" : "+r"(x)); \
        return x ^ (N); \
    }
BLOCK(0) BLOCK(1) BLOCK(2) BLOCK(3) BLOCK(4) BLOCK(5) BLOCK(6) BLOCK(7)
BLOCK(8) BLOCK(9) BLOCK(10) BLOCK(11) BLOCK(12) BLOCK(13) BLOCK(14) BLOCK(15)
typedef uint32_t (*block_t)(uint32_t);
static const block_t blocks[] = {block_0, block_1, block_2, block_3, block_4, block_5, block_6, block_7,
                                block_8, block_9, block_10, block_11, block_12, block_13, block_14, block_15};

int main(void)
{
    if (initialized != 0x12345678u) return 1;
    uint32_t x = initialized, expected = x;
    for (unsigned i = 0; i < 1024; i++) {
        if (state[i]) return 2;
        state[i] = i + 7u;
    }
    for (unsigned i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++) {
        x = blocks[i](x);
        expected = (expected + 4096u) ^ i;
    }
    if (x != expected || state[1023] != 1030u) return 3;
    initialized = x;
    return dyad_klog(DYAD_LOG_INFO, message) < 0 ? 4 : 0;
}
