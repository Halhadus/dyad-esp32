/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_XTENSA_WCL_H
#define DYAD_XTENSA_WCL_H

#define WCL_MESSAGE_WORD 0x50000000
#define WCL_MESSAGE_LAST 6

#ifndef __ASSEMBLER__
#include <dyad/kernel.h>

static inline bool wcl_address_readback(uint32_t expected, uint32_t actual, bool rev_02)
{
    if (actual == expected) return true;
    /* The reported v0.2 IRAM readback omits the CPU instruction-space bit. */
    return rev_02 && expected >= 0x40370000u && expected < 0x403a0000u &&
           actual == (expected & ~BIT(30));
}

static inline uint32_t wcl_direct_jump(uint32_t from, uint32_t to)
{
    return (((to - from - 4u) & 0x3ffffu) << 6) | 6u;
}

#endif /* !__ASSEMBLER__ */
#endif
