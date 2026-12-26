/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

#define DBG_DRAM_LOW  0x3fc88000u
#define DBG_DRAM_HIGH 0x3fcefff0u

static void set_ibreak(uint8_t slot, uint32_t addr, bool en)
{
    uint32_t mask = 0;
    __asm__ volatile("rsr.ibreakenable %0" : "=r"(mask));
    if (slot == 0) {
        if (en) { __asm__ volatile("wsr.ibreaka0 %0" :: "r"(addr)); mask |= 1u; }
        else mask &= ~1u;
    } else {
        if (en) { __asm__ volatile("wsr.ibreaka1 %0" :: "r"(addr)); mask |= 2u; }
        else mask &= ~2u;
    }
    __asm__ volatile("wsr.ibreakenable %0; isync" :: "r"(mask));
}

static void set_dbreak(uint8_t slot, uint32_t addr, uint8_t kind, bool en)
{
    /* DBREAKC: bits 5..0 mask (0x3f = exact byte), bit 30 load, bit 31 store */
    uint32_t ctrl = 0;
    if (en) {
        ctrl = 0x3fu;
        if (kind & 1u) ctrl |= BIT(30);
        if (kind & 2u) ctrl |= BIT(31);
    }
    if (slot == 0) {
        __asm__ volatile("wsr.dbreaka0 %0; wsr.dbreakc0 %1; isync" :: "r"(addr), "r"(ctrl));
    } else {
        __asm__ volatile("wsr.dbreaka1 %0; wsr.dbreakc1 %1; isync" :: "r"(addr), "r"(ctrl));
    }
}

static uint8_t sp_mon_mask = 0;
static volatile uint32_t guard_checks = 0;

void arch_dbg_set_sp_bounds(int core, uintptr_t min_addr, uintptr_t max_addr)
{
    if (!sp_mon_mask || min_addr >= max_addr) return;
    if (core == 0) {
        REG_CLR_BIT(ASSIST_DBG_CORE0_MONTR_ENA, ASSIST_DBG_SP_SPILL_BITS);
        REG_WRITE(ASSIST_DBG_CORE0_SP_MIN, (uint32_t)min_addr);
        REG_WRITE(ASSIST_DBG_CORE0_SP_MAX, (uint32_t)max_addr);
        REG_WRITE(ASSIST_DBG_CORE0_INTR_CLR, ASSIST_DBG_SP_SPILL_BITS);
        REG_SET_BIT(ASSIST_DBG_CORE0_MONTR_ENA, ASSIST_DBG_SP_SPILL_BITS);
    } else if (core == 1) {
        REG_CLR_BIT(ASSIST_DBG_CORE1_MONTR_ENA, ASSIST_DBG_SP_SPILL_BITS);
        REG_WRITE(ASSIST_DBG_CORE1_SP_MIN, (uint32_t)min_addr);
        REG_WRITE(ASSIST_DBG_CORE1_SP_MAX, (uint32_t)max_addr);
        REG_WRITE(ASSIST_DBG_CORE1_INTR_CLR, ASSIST_DBG_SP_SPILL_BITS);
        REG_SET_BIT(ASSIST_DBG_CORE1_MONTR_ENA, ASSIST_DBG_SP_SPILL_BITS);
    }
    guard_checks++;
}

void arch_dbg_clear_sp_bounds(int core)
{
    if (core == 0) {
        REG_CLR_BIT(ASSIST_DBG_CORE0_MONTR_ENA, ASSIST_DBG_SP_SPILL_BITS);
        REG_WRITE(ASSIST_DBG_CORE0_INTR_CLR, ASSIST_DBG_SP_SPILL_BITS);
    } else if (core == 1) {
        REG_CLR_BIT(ASSIST_DBG_CORE1_MONTR_ENA, ASSIST_DBG_SP_SPILL_BITS);
        REG_WRITE(ASSIST_DBG_CORE1_INTR_CLR, ASSIST_DBG_SP_SPILL_BITS);
    }
}

static int dbg_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    if (cmd == DYAD_DBG_GET_INFO) {
        struct dyad_dbg_info *info = arg;
        uint8_t mon = sp_mon_mask;
        if (REG_READ(ASSIST_DBG_CORE0_MONTR_ENA) & ASSIST_DBG_SP_SPILL_BITS) mon |= 1u;
        if (REG_READ(ASSIST_DBG_CORE1_MONTR_ENA) & ASSIST_DBG_SP_SPILL_BITS) mon |= 2u;
        uint8_t spill = 0;
        if (REG_READ(ASSIST_DBG_CORE0_INTR_RAW) & ASSIST_DBG_SP_SPILL_BITS) spill |= 1u;
        if (REG_READ(ASSIST_DBG_CORE1_INTR_RAW) & ASSIST_DBG_SP_SPILL_BITS) spill |= 2u;
        bool use_c1 = (spill & 2u) && !(spill & 1u);
        info->sp_mon_enabled = mon;
        info->sp_spilled = spill;
        info->_pad = 0;
        info->sp_min = use_c1 ? REG_READ(ASSIST_DBG_CORE1_SP_MIN) : REG_READ(ASSIST_DBG_CORE0_SP_MIN);
        info->sp_max = use_c1 ? REG_READ(ASSIST_DBG_CORE1_SP_MAX) : REG_READ(ASSIST_DBG_CORE0_SP_MAX);
        info->spill_pc = use_c1 ? REG_READ(ASSIST_DBG_CORE1_SP_PC) : REG_READ(ASSIST_DBG_CORE0_SP_PC);
        return 0;
    }
    if (cmd == DYAD_DBG_SET_BP) {
        const struct dyad_dbg_bp *bp = arg;
        if (bp->slot > 1) return -EINVAL;
        set_ibreak(bp->slot, bp->addr, bp->enable != 0);
        return 0;
    }
    if (cmd == DYAD_DBG_SET_WP) {
        const struct dyad_dbg_bp *wp = arg;
        if (wp->slot > 1 || wp->kind > 3) return -EINVAL;
        set_dbreak(wp->slot, wp->addr, wp->kind, wp->enable != 0);
        return 0;
    }
    return -ENOTTY;
}

static ssize_t dbg_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (f->pos > 0) return 0;
    uint32_t ccount = 0;
    __asm__ volatile("rsr.ccount %0" : "=r"(ccount));
    int len = snprintf(buf, n,
        "core0: sp_mon=%u sp_min=0x%08x sp_max=0x%08x spilled=%u pc=0x%08x\n"
        "core1: sp_mon=%u sp_min=0x%08x sp_max=0x%08x spilled=%u pc=0x%08x\n"
        "guard_switches=%u ccount=%u\n",
        (sp_mon_mask & 1u) ? 1u : 0u,
        (unsigned)REG_READ(ASSIST_DBG_CORE0_SP_MIN),
        (unsigned)REG_READ(ASSIST_DBG_CORE0_SP_MAX),
        (REG_READ(ASSIST_DBG_CORE0_INTR_RAW) & ASSIST_DBG_SP_SPILL_BITS) ? 1u : 0u,
        (unsigned)REG_READ(ASSIST_DBG_CORE0_SP_PC),
        (sp_mon_mask & 2u) ? 1u : 0u,
        (unsigned)REG_READ(ASSIST_DBG_CORE1_SP_MIN),
        (unsigned)REG_READ(ASSIST_DBG_CORE1_SP_MAX),
        (REG_READ(ASSIST_DBG_CORE1_INTR_RAW) & ASSIST_DBG_SP_SPILL_BITS) ? 1u : 0u,
        (unsigned)REG_READ(ASSIST_DBG_CORE1_SP_PC),
        (unsigned)guard_checks,
        (unsigned)ccount);
    if (len < 0) return len;
    len = (int)MIN((size_t)len, n ? n - 1 : 0);
    f->pos += len;
    return len;
}

static const struct dev_ops dbg_ops = { .read = dbg_read, .ioctl = dbg_ioctl };

static int dbg_dev_init(void)
{
    REG_WRITE(ASSIST_DBG_CORE0_SP_MIN, DBG_DRAM_LOW);
    REG_WRITE(ASSIST_DBG_CORE0_SP_MAX, DBG_DRAM_HIGH);
    REG_WRITE(ASSIST_DBG_CORE0_INTR_CLR, ASSIST_DBG_SP_SPILL_BITS);
    REG_SET_BIT(ASSIST_DBG_CORE0_MONTR_ENA, ASSIST_DBG_SP_SPILL_BITS);
    REG_WRITE(ASSIST_DBG_CORE1_SP_MIN, DBG_DRAM_LOW);
    REG_WRITE(ASSIST_DBG_CORE1_SP_MAX, DBG_DRAM_HIGH);
    REG_WRITE(ASSIST_DBG_CORE1_INTR_CLR, ASSIST_DBG_SP_SPILL_BITS);
    REG_SET_BIT(ASSIST_DBG_CORE1_MONTR_ENA, ASSIST_DBG_SP_SPILL_BITS);
    sp_mon_mask = 0x3u;
    return dev_register("debug", &dbg_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(dbg_dev_init);
