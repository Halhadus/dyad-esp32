/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_XTENSA_WCL_H
#define DYAD_XTENSA_WCL_H

#include <dyad/kernel.h>

static inline bool wcl_address_readback(uint32_t expected, uint32_t actual, bool rev_02)
{
    if (actual == expected) return true;
    /* The reported v0.2 IRAM readback omits the CPU instruction-space bit. */
    return rev_02 && expected >= 0x40370000u && expected < 0x403a0000u &&
           actual == (expected & ~BIT(30));
}

#endif
