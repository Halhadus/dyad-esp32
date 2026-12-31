/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/proc.h>
#include "regs.h"
#include "wcl.h"

#define PMS_BASE 0x600c1000u
#define PMS_SPLIT_LOCK (PMS_BASE + 0xc0u)
#define PMS_I_D_SPLIT (PMS_BASE + 0xc4u)
#define PMS_IRAM_SPLIT0 (PMS_BASE + 0xc8u)
#define PMS_IRAM_SPLIT1 (PMS_BASE + 0xccu)
#define PMS_DRAM_SPLIT0 (PMS_BASE + 0xd0u)
#define PMS_DRAM_SPLIT1 (PMS_BASE + 0xd4u)
#define PMS_IRAM_LOCK (PMS_BASE + 0xd8u)
#define PMS_IRAM_WORLD (PMS_BASE + 0xe0u)
#define PMS_DRAM_LOCK (PMS_BASE + 0xfcu)
#define PMS_DRAM_WORLD (PMS_BASE + 0x100u)
#define SRAM_I_D_ALIAS 0x6f0000u
#define PMS_READ BIT(0)
#define PMS_WRITE BIT(1)
#define PMS_EXEC BIT(2)

static uint32_t split_register(uint32_t iram)
{
    uint32_t value = ((iram >> 8u) & 0xffu) << 14u;
    for (unsigned i = 0; i < 7; i++) {
        uint32_t base = 0x40370000u + i * 0x10000u;
        uint32_t category = iram < base ? 3u : iram - base < 0x10000u ? 2u : 0u;
        value |= category << (i * 2u);
    }
    return value;
}

XIP_TEXT int arch_pms_init(void)
{
    if (!CONFIG_PMS_KERNEL_TEXT) return -EOPNOTSUPP;
    if ((REG_READ(PMS_SPLIT_LOCK) | REG_READ(PMS_IRAM_LOCK) | REG_READ(PMS_DRAM_LOCK)) & 1u)
        return -EBUSY;

    /* IRAM split 0 is the end of kernel text. The main split matches the
       beginning of kernel DRAM through the instruction alias. */
    const uint32_t text_end = APP_IRAM;
    const uint32_t app_end = APP_IRAM + APP_ARENAS * APP_IRAM_SIZE;
    const uint32_t data_start = 0x3fcb0000u + SRAM_I_D_ALIAS;
    if (app_end != data_start) return -EINVAL;

    const uint32_t regs[] = { PMS_I_D_SPLIT, PMS_IRAM_SPLIT0, PMS_IRAM_SPLIT1,
        PMS_DRAM_SPLIT0, PMS_DRAM_SPLIT1, PMS_IRAM_WORLD, PMS_DRAM_WORLD };
    const uint32_t rx = PMS_READ | PMS_EXEC, rw = PMS_READ | PMS_WRITE;
    uint32_t before[ARRAY_SIZE(regs)];
    for (size_t i = 0; i < ARRAY_SIZE(regs); i++) before[i] = REG_READ(regs[i]);
    const uint32_t values[] = {
        split_register(app_end), split_register(text_end), split_register(text_end),
        split_register(text_end), split_register(text_end),
        (before[5] & ~0xfffu) | rx | (rx << 3) | ((rx | PMS_WRITE) << 6),
        (before[6] & ~0xffu) | PMS_READ | (PMS_READ << 2) | (PMS_READ << 4) | (rw << 6),
    };
    for (size_t i = 0; i < ARRAY_SIZE(regs); i++) REG_WRITE(regs[i], values[i]);
    memw();
    for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
        if (REG_READ(regs[i]) == values[i]) continue;
        for (size_t j = 0; j < ARRAY_SIZE(regs); j++) REG_WRITE(regs[j], before[j]);
        memw();
        return -ENODEV;
    }
    REG_WRITE(PMS_SPLIT_LOCK, 1);
    REG_WRITE(PMS_IRAM_LOCK, 1);
    REG_WRITE(PMS_DRAM_LOCK, 1);
    memw();
    return 0;
}

/* World 1 receives only the scheduled arena's instruction/data regions.
   Protected execution uses CPU0 because the split lines are global. */
#include <dyad/irq.h>
#include <dyad/sched.h>

#define WCL_BASE 0x600d0000u
#define WCL_ENTRY_CHECK (WCL_BASE + 0x7cu)
#define WCL_ENTRY_STATUS (WCL_BASE + 0x80u)
#define WCL_MESSAGE_ADDR (WCL_BASE + 0x100u)
#define WCL_MESSAGE_MAX (WCL_BASE + 0x104u)
#define WCL_TRIGGER (WCL_BASE + 0x140u)
#define WCL_PREPARE (WCL_BASE + 0x144u)
#define WCL_UPDATE (WCL_BASE + 0x148u)
#define WCL_CANCEL (WCL_BASE + 0x14cu)
#define PMS_IRAM_W1 (PMS_BASE + 0xdcu)
#define PMS_PIF_W1 (PMS_BASE + 0x138u)
#define PMS_RTC_W1 (PMS_BASE + 0x14cu)
#define PMS_RTC_SLOW_SPLIT (PMS_BASE + 0x150u)
#define PMS_RTC_SLOW (PMS_BASE + 0x154u)
#define PMS_RTC_SLOW_ALIAS (PMS_BASE + 0x15cu)
#define PMS_RTC_SPLIT_W1_MASK (0x7ffu << 11)
#define PMS_RTC_SPLIT_ONE_WORD (1u << 11)
#define PMS_RTC_W1_MASK (0x3fu << 6)
#define PMS_VEC_MASK (PMS_BASE + 0x1bcu)
#define PMS_VEC_W0 (PMS_BASE + 0x1c0u)
#define PMS_VEC_W1 (PMS_BASE + 0x1c4u)
#define PMS_FLASH_ATTR0 0x60026028u
#define PMS_CACHE_ENA (DR_EXTMEM_BASE + 0xe8u)
#define PMS_CACHE_CLR (DR_EXTMEM_BASE + 0xecu)
#define PMS_CACHE_STATUS (DR_EXTMEM_BASE + 0xf0u)
#define PMS_CACHE_REJECT (BIT(4) | BIT(2))
#define PMS_IRQ 13

extern char _vector_base[];
extern char _protected_gate[];
extern const uint32_t _world1_probe_instruction[];
extern int efuse_get_chip_rev(uint8_t *major, uint8_t *minor);
static bool world_ready;
static bool world_fault;
static bool world_rev_02;
static unsigned world_arena, world_slots;
static const uintptr_t monitor[] = { PMS_BASE + 0xe8u, PMS_BASE + 0x108u, PMS_BASE + 0x1a0u };

static void world_violation_irq(void *arg)
{
    (void)arg;
    for (unsigned i = 0; i < ARRAY_SIZE(monitor); i++) {
        uintptr_t reg = monitor[i];
        if (!(REG_READ(reg + 4u) & 1u)) continue;
        world_fault = true;
        REG_WRITE(reg, 3u);
        REG_WRITE(reg, 2u);
    }
    uint32_t cache_rejected = REG_READ(PMS_CACHE_STATUS) & PMS_CACHE_REJECT;
    if (cache_rejected) {
        world_fault = true;
        REG_WRITE(PMS_CACHE_CLR, cache_rejected);
    }
}

XIP_TEXT int arch_world_init(void)
{
    if (!CONFIG_WORLD1) return -EOPNOTSUPP;
    if (REG_READ(PMS_SPLIT_LOCK) & 1u) return -EBUSY;
    const uint32_t start = (uintptr_t)_protected_data;
    const uint32_t end = start + APP_DRAM_SIZE + PROC_USER_STACK;
    const uint32_t regs[] = {
        PMS_I_D_SPLIT, PMS_IRAM_SPLIT0, PMS_IRAM_SPLIT1, PMS_DRAM_SPLIT0, PMS_DRAM_SPLIT1,
        PMS_IRAM_W1, PMS_DRAM_WORLD, PMS_PIF_W1, PMS_PIF_W1 + 4, PMS_PIF_W1 + 8, PMS_PIF_W1 + 12,
        PMS_RTC_W1, PMS_FLASH_ATTR0, PMS_FLASH_ATTR0 + 4, PMS_FLASH_ATTR0 + 8, PMS_FLASH_ATTR0 + 12,
        PMS_VEC_MASK, PMS_VEC_W0, PMS_VEC_W1, WCL_BASE, WCL_MESSAGE_ADDR, WCL_MESSAGE_MAX,
        PMS_RTC_SLOW_SPLIT, PMS_RTC_SLOW, PMS_RTC_SLOW_ALIAS,
        WCL_ENTRY_CHECK,
    };
    uint32_t before[ARRAY_SIZE(regs)];
    for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) before[i] = REG_READ(regs[i]);
    const uint32_t values[] = {
        split_register(APP_IRAM + APP_ARENAS * APP_IRAM_SIZE), split_register(APP_IRAM),
        split_register(APP_IRAM + APP_IRAM_SIZE), split_register(start + SRAM_I_D_ALIAS),
        split_register(end + SRAM_I_D_ALIAS),
        (before[5] & ~0x1fffffu) | ((PMS_READ | PMS_EXEC) << 3),
        (before[6] & ~((0xfffu << 12) | (3u << 26))) | ((PMS_READ | PMS_WRITE) << 16),
        0, 0, 0, 0, before[11] & ~(0x3fu << 6),
        (before[12] & ~(7u << 3)) | BIT(6), (before[13] & ~(7u << 3)) | BIT(6),
        (before[14] & ~(7u << 3)) | BIT(6), (before[15] & ~(7u << 3)) | BIT(6),
        0, ((uintptr_t)_vector_base >> 10) | (3u << 22), APP_IRAM >> 10,
        (uintptr_t)_protected_gate, WCL_MESSAGE_WORD, WCL_MESSAGE_LAST,
        /* Only the mailbox word needs RTC slow data access in World 1. */
        (before[22] & ~PMS_RTC_SPLIT_W1_MASK) | PMS_RTC_SPLIT_ONE_WORD,
        (before[23] & ~PMS_RTC_W1_MASK) | ((PMS_READ | PMS_WRITE) << 6),
        before[24] & ~PMS_RTC_W1_MASK,
        BIT(1),
    };
    STATIC_ASSERT(ARRAY_SIZE(regs) == ARRAY_SIZE(values), "World 1 register settings");
    STATIC_ASSERT(ARRAY_SIZE(regs) <= 32, "World 1 mismatch mask");
    for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) REG_WRITE(regs[i], values[i]);
    memw();
    uint32_t actual[ARRAY_SIZE(regs)];
    uint32_t mismatch = 0;
    uint8_t major, minor;
    efuse_get_chip_rev(&major, &minor);
    world_rev_02 = major == 0 && minor == 2;
    for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) {
        actual[i] = REG_READ(regs[i]);
        /* ESP32-S3 v0.2 reads the SRAM instruction address of entry 1
         * without bit 30. The write still uses the CPU instruction address. */
        if (regs[i] == WCL_BASE && values[i] < APP_IRAM &&
            wcl_address_readback(values[i], actual[i], world_rev_02)) continue;
        if (actual[i] != values[i]) mismatch |= BIT(i);
    }
    if (mismatch) {
        for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) REG_WRITE(regs[i], before[i]);
        memw();
        for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) {
            if (!(mismatch & BIT(i))) continue;
            klog_warn("pms", "World 1 register 0x%x read 0x%x, expected 0x%x",
                      (unsigned)regs[i], (unsigned)actual[i], (unsigned)values[i]);
        }
        return -ENODEV;
    }
    irq_attach(0, 85, PMS_IRQ, world_violation_irq, NULL);
    for (unsigned i = 0; i < ARRAY_SIZE(monitor); i++) {
        REG_WRITE(monitor[i], 3);
        REG_WRITE(monitor[i], 2);
        if (i > 0) irq_attach(0, 85 + i, PMS_IRQ, world_violation_irq, NULL);
    }
    REG_WRITE(PMS_CACHE_CLR, PMS_CACHE_REJECT);
    REG_SET_BIT(PMS_CACHE_ENA, PMS_CACHE_REJECT);
    irq_attach(0, 94, PMS_IRQ, world_violation_irq, NULL);
    memw();
    world_ready = true;
    klog_info("pms", "CPU0 World 1 executable, data and peripheral policy enabled");
    return 0;
}

bool arch_world_available(void) { return world_ready; }

void arch_world_vectors(unsigned arena)
{
    uintptr_t base = APP_IRAM + arena * APP_IRAM_SIZE;
    volatile uint32_t *vectors = (volatile uint32_t *)base;
    const uint32_t *source = (const uint32_t *)_vector_base;
    for (unsigned i = 0; i < 0x180u / 4u; i++) vectors[i] = source[i];

    /* Window spill/fill stays in World 1. General exceptions enter via the
       only registered World 0 gate. S3's protected CPU uses level-one IRQs. */
    const uint32_t entries[] = {0x180, 0x1c0, 0x200, 0x240, 0x280, 0x2c0, 0x300, 0x340, 0x3c0};
    uintptr_t gate = (uintptr_t)_protected_gate;
    for (unsigned i = 0; i < ARRAY_SIZE(entries); i++) {
        int32_t delta = (int32_t)(gate - (base + entries[i] + 4u));
        if (delta < -0x20000 || delta > 0x1ffff) {
            vectors[entries[i] / 4u] = 0x00000006u; /* self-loop fallback */
            continue;
        }
        vectors[entries[i] / 4u] = wcl_direct_jump(base + entries[i], gate);
    }
    vectors[PROC_WORLD1_PROBE_OFFSET / 4] = *_world1_probe_instruction;
    __asm__ volatile("memw; isync" ::: "memory");
}

bool arch_world_trap(void)
{
    if (!world_ready || cpu_id() != 0) return false;
    uint32_t status = REG_READ(WCL_ENTRY_STATUS);
    if (status & BIT(0)) {
        REG_WRITE(WCL_ENTRY_STATUS, 0);
        return true;
    }
    return false;
}

bool arch_world_fault(void)
{
    if (!world_ready || cpu_id() != 0) return false;
    world_violation_irq(NULL);
    bool fault = world_fault;
    world_fault = false;
    return fault;
}

void arch_world_prepare(struct proc_frame *frame)
{
    if (!(frame->word[17] & BIT(5))) return;
    struct thread *t = current_thread();
    if (!t || !t->proc || !t->proc->protected) return;
    struct proc *p = t->proc;
    if (!world_ready || cpu_id() != 0) proc_exit(p, -EIO);
    unsigned arena = p->arena;
    if (world_arena != arena || world_slots != p->arena_slots) {
        uintptr_t ibase = (uintptr_t)p->image_base;
        uintptr_t dbase = (uintptr_t)proc_protected_data(arena);
        const uint32_t regs[] = { PMS_IRAM_SPLIT0, PMS_IRAM_SPLIT1,
                                  PMS_DRAM_SPLIT0, PMS_DRAM_SPLIT1, PMS_VEC_W1 };
        const uint32_t values[] = {
            split_register(ibase), split_register(ibase + proc_iram_size(p)),
            split_register(dbase + SRAM_I_D_ALIAS),
            split_register(dbase + p->arena_slots * PROC_WORLD1_STRIDE + SRAM_I_D_ALIAS), ibase >> 10,
        };
        for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) REG_WRITE(regs[i], values[i]);
        memw();
        for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) {
            if (REG_READ(regs[i]) == values[i]) continue;
            world_ready = false;
            proc_exit(p, -EIO);
        }
        world_arena = arena;
        world_slots = p->arena_slots;
    }
    uint32_t pc = frame->word[16];
    uintptr_t base = (uintptr_t)p->image_base;
    uintptr_t code = base + PROC_WORLD1_VECTOR_SIZE;
    uintptr_t resume = base + PROC_WORLD1_RESUME_OFFSET;
    if (!p->world_started) {
        if (pc != base + PROC_WORLD1_PROBE_OFFSET) proc_exit(p, -EFAULT);
    } else if (pc - code >= proc_iram_size(p) - PROC_WORLD1_VECTOR_SIZE &&
               (pc != resume || !p->world_resume_valid)) {
        proc_exit(p, -EFAULT);
    }

    /* On v0.2, use a word-aligned WCL target for unaligned return PCs.
       The kernel-owned jump preserves every register in the user frame. */
    uint32_t trigger_pc = pc;
    if (world_rev_02 && (pc & 3u)) {
        *(volatile uint32_t *)resume = wcl_direct_jump(resume, pc);
        p->world_resume_valid = true;
        trigger_pc = resume;
        __asm__ volatile("memw; isync" ::: "memory");
    }

    REG_WRITE(WCL_PREPARE, BIT(1));
    REG_WRITE(WCL_TRIGGER, trigger_pc);
    memw();
    uint32_t trigger = REG_READ(WCL_TRIGGER);
    if (!wcl_address_readback(trigger_pc, trigger, world_rev_02)) {
        REG_WRITE(WCL_CANCEL, 1);
        memw();
        klog_warn("pms", "World 1 pid=%d return=0x%x trigger=0x%x read=0x%x",
                  p->pid, (unsigned)pc, (unsigned)trigger_pc, (unsigned)trigger);
        proc_exit(p, -EIO);
    }
    frame->word[16] = trigger_pc;
    REG_WRITE(WCL_UPDATE, 1);
    __asm__ volatile("memw; isync" ::: "memory");
}
