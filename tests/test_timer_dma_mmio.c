/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <dyad/kernel.h>
#include "../kernel/arch/xtensa/regs.h"
#include "../kernel/arch/xtensa/wcl.h"

static uint32_t registers[0xd0000 / sizeof(uint32_t)];
static unsigned pm_refs[32];
static unsigned capture_reads, prescale_resets;
static bool capture_stuck;
static bool copy_done;

static uint32_t *reg(uint32_t addr)
{
    assert(addr >= 0x60000000 && addr < 0x600d0000 && !(addr & 3));
    return &registers[(addr - 0x60000000) / 4];
}

static void finish_copy(void);

static uint32_t read_reg(uint32_t addr)
{
    if (addr == TIMG_T_UPDATE_REG(1, 1) && *reg(addr) && !capture_stuck && ++capture_reads == 2) {
        *reg(TIMG_T_LO_REG(1, 1)) = 0x89abcdef;
        *reg(TIMG_T_HI_REG(1, 1)) = 0xfff54321;
        *reg(addr) = 0;
    }
    return *reg(addr);
}

static void write_reg(uint32_t addr, uint32_t value)
{
    if (addr == TIMG_T_UPDATE_REG(1, 1)) {
        assert(value == BIT(31));
        capture_reads = 0;
    } else if (addr == TIMG_T_CONFIG_REG(1, 1) && (value & BIT(12))) {
        assert(!(value & (BIT(31) | BIT(10))));
        prescale_resets++;
        value &= ~BIT(12);
    } else if (addr == TIMG_INT_CLR_REG(1)) {
        *reg(TIMG_INT_RAW_REG(1)) &= ~value;
    } else if (addr == GDMA_IN_LINK(0) && (value & BIT(22)) && copy_done) {
        assert(*reg(GDMA_IN_CONF0(0)) & BIT(4));
        finish_copy();
    } else if (addr == GDMA_IN_INT_CLR(0)) {
        *reg(GDMA_IN_INT_RAW(0)) &= ~value;
    } else if (addr == GDMA_OUT_INT_CLR(0)) {
        *reg(GDMA_OUT_INT_RAW(0)) &= ~value;
    }
    *reg(addr) = value;
}

#undef REG_READ
#undef REG_WRITE
#undef REG_SET_BIT
#undef REG_CLR_BIT
#define REG_READ(addr) read_reg(addr)
#define REG_WRITE(addr, val) write_reg(addr, val)
#define REG_SET_BIT(addr, bits) write_reg(addr, read_reg(addr) | (bits))
#define REG_CLR_BIT(addr, bits) write_reg(addr, read_reg(addr) & ~(bits))
#include "../kernel/drivers/gptimer.c"
#include "../kernel/drivers/gdma.c"

static void finish_copy(void)
{
    in_descs[0][0].ctrl &= ~GDMA_DESC_OWNER;
    *reg(GDMA_IN_INT_RAW(0)) |= BIT(1);
}

uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t state) { (void)state; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { return __sync_lock_test_and_set(p, v); }
int pm_runtime_get(unsigned id) { pm_refs[id]++; return 0; }
void pm_runtime_put(unsigned id) { assert(pm_refs[id] > 0); pm_refs[id]--; }
void comp_reinit(struct completion *c) { c->done = 0; }
void comp_complete_all(struct completion *c) { c->done = 1; }
int comp_wait_timeout(struct completion *c, ktime_t t) { return c->done ? 0 : -ETIMEDOUT; }
static bool fake_psram;
static unsigned wb_count, inv_count;
void *psram_base(void) { return fake_psram ? (void *)(uintptr_t)PSRAM_DADDR_BASE : NULL; }
size_t psram_size(void) { return fake_psram ? 2u * 1024u * 1024u : 0; }
void cache_sync_range(void *addr, size_t n, int flags) { if (flags & DYAD_CACHE_WB_D) wb_count++; if (flags & DYAD_CACHE_INV_D) inv_count++; }
void trace_record_event(uint16_t type, uint8_t subsys, uint32_t arg0, uint32_t arg1) {}

static void test_timer(void)
{
    void *timer = (void *)(uintptr_t)3;
    struct dyad_gptimer_cfg cfg = { .divider = 80, .enable = 1, .count_up = 1, .alarm_en = 1, .alarm_val = 200 };
    struct dyad_gptimer_val val;
    uint32_t timeout = 1;
    *reg(TIMG_INT_ENA_REG(1)) = BIT(0);
    for (unsigned round = 0; round < 3; round++) {
        cfg.enable = 1;
        assert(gpt_ioctl(timer, NULL, DYAD_GPT_SET_CFG, &cfg) == 0);
        assert(pm_refs[DYAD_PM_TG1] == 1);
        assert(read_reg(TIMG_INT_ENA_REG(1)) == (BIT(0) | BIT(1)));
        assert(gpt_ioctl(timer, NULL, DYAD_GPT_WAIT, &timeout) == -ETIMEDOUT);
        assert(gpt_ioctl(timer, NULL, DYAD_GPT_GET_VAL, &val) == 0);
        assert(capture_reads == 2 && val.count == 0x35432189abcdefULL && !val.alarm_fired);
        *reg(TIMG_INT_RAW_REG(1)) = BIT(0) | BIT(1);
        gpt3_isr(NULL);
        assert(read_reg(TIMG_INT_RAW_REG(1)) == BIT(0));
        assert(gpt_ioctl(timer, NULL, DYAD_GPT_WAIT, &timeout) == 0);
        assert(gpt_ioctl(timer, NULL, DYAD_GPT_GET_VAL, &val) == 0 && val.alarm_fired);
        cfg.enable = 0;
        cfg.alarm_en = 0;
        assert(gpt_ioctl(timer, NULL, DYAD_GPT_SET_CFG, &cfg) == 0);
        assert(pm_refs[DYAD_PM_TG1] == 0 && read_reg(TIMG_INT_ENA_REG(1)) == BIT(0));
        cfg.alarm_en = 1;
    }
    assert(prescale_resets == 6);
    capture_stuck = true;
    assert(gpt_ioctl(timer, NULL, DYAD_GPT_GET_VAL, &val) == -ETIMEDOUT);
    assert(pm_refs[DYAD_PM_TG1] == 0);
    puts("[PASS] GPTimer repeated configuration, synchronized capture, and alarm handling");
}

static void test_dma_copy_teardown(void)
{
    uint32_t src[4] = {0}, dst[4] = {0};
    copy_done = true;
    assert(gdma_mem2mem_xfer(0, dst, src, sizeof(src), false, 9) == 0);
    assert(!(read_reg(GDMA_IN_CONF0(0)) & BIT(4)));
    assert(read_reg(GDMA_IN_PERI_SEL(0)) == 0x3f);
    assert(read_reg(GDMA_OUT_PERI_SEL(0)) == 0x3f);

    copy_done = false;
    assert(gdma_mem2mem_xfer(0, dst, src, sizeof(src), false, 9) == -ETIMEDOUT);
    assert(!(read_reg(GDMA_IN_CONF0(0)) & BIT(4)));
    assert(read_reg(GDMA_IN_PERI_SEL(0)) == 0x3f);
    assert(read_reg(GDMA_OUT_PERI_SEL(0)) == 0x3f);
    gdma_timeouts = 0;
    puts("[PASS] GDMA copies disconnect the RX/TX loop on success and timeout");
}

static void test_dma(void)
{
    ch_rx_peri[0] = -1;
    ch_tx_peri[0] = GDMA_PERI_SHA;
    out_descs[0][0].ctrl = GDMA_DESC_OWNER;
    pm_held_mask = BIT(0);
    pm_refs[DYAD_PM_GDMA] = 1;
    *reg(GDMA_OUT_PERI_SEL(0)) = GDMA_PERI_SHA;
    *reg(GDMA_OUT_INT_ENA(0)) = BIT(3);
    *reg(GDMA_OUT_INT_RAW(0)) = BIT(3);
    assert(gdma_periph_wait(0, false, true) == 0);
    assert(read_reg(GDMA_OUT_INT_RAW(0)) == 0 && pm_refs[DYAD_PM_GDMA] == 0);
    assert(read_reg(GDMA_OUT_PERI_SEL(0)) == 0x3f && read_reg(GDMA_OUT_INT_ENA(0)) == 0);

    *reg(GDMA_OUT_INT_RAW(0)) = BIT(3) | BIT(2);
    assert(gdma_periph_wait(0, false, true) == -EIO);
    *reg(GDMA_OUT_INT_RAW(0)) = BIT(0);
    assert(gdma_periph_wait(0, false, true) == -ETIMEDOUT);
    assert(gdma_errors == 1 && gdma_timeouts == 1);
    puts("[PASS] GDMA polling observes whole-chain TX completion and rejects errors");
}

static void test_dma_periph_chain(void)
{
    void *rx = (void *)(uintptr_t)0x3fc90000u;
    const void *tx = (const void *)(uintptr_t)0x3fca0000u;
    const size_t n = GDMA_MAX_CHUNK + 64u;
    assert(gdma_periph_start(0, GDMA_PERI_SPI2, rx, n, NULL, 0) == 0);
    assert((in_descs[0][0].ctrl & 0xfffu) == GDMA_MAX_CHUNK);
    assert((in_descs[0][1].ctrl & 0xfffu) == 64 && in_descs[0][1].next_addr == 0);
    assert(in_descs[0][1].buf_addr == (uint32_t)(uintptr_t)rx + GDMA_MAX_CHUNK);
    assert(gdma_periph_stop(0, GDMA_DIR_RX) == 0 && pm_refs[DYAD_PM_GDMA] == 0);
    assert(gdma_periph_start(0, GDMA_PERI_SPI2, NULL, 0, tx, n) == 0);
    assert(!(out_descs[0][0].ctrl & GDMA_DESC_SUC_EOF) && (out_descs[0][1].ctrl & GDMA_DESC_SUC_EOF));
    assert(gdma_periph_stop(0, GDMA_DIR_TX) == 0 && pm_refs[DYAD_PM_GDMA] == 0);
    assert(gdma_periph_start(0, GDMA_PERI_SPI2, rx, n, (void *)1, n) == -EINVAL);
    assert(gdma_periph_start(0, GDMA_PERI_SPI2, rx, GDMA_MAX_TRANSFER + 1, NULL, 0) == -E2BIG);
    assert(gdma_periph_start(0, GDMA_PERI_SPI2, NULL, 0, NULL, 0) == -EINVAL);
    assert(ch_rx_peri[0] == -1 && ch_tx_peri[0] == -1 && pm_refs[DYAD_PM_GDMA] == 0);
    puts("[PASS] GDMA contiguous transfers form complete chains and reject invalid duplex requests");
}

static void rx_callback(int ch, enum gdma_dir dir, int rc, void *arg)
{
    assert(ch == 0 && dir == GDMA_DIR_RX && rc == 0);
    assert(inv_count == 2 && rx_done[0].done);
    *(bool *)arg = true;
}

static void test_psram_dma(void)
{
    fake_psram = true;
    void *rx = (void *)(uintptr_t)PSRAM_DADDR_BASE;
    void *tx = (void *)(uintptr_t)(PSRAM_DADDR_BASE + 4096u);
    const void *sram = (const void *)(uintptr_t)0x3fc90000u;
    gdma_psram_ready = gdma_psram2psram_ready = false;
    assert(!gdma_addr_dma_ok(rx, 256) && !gdma_can_use(rx, sram, 256));
    gdma_psram_ready = true;
    assert(gdma_addr_dma_ok(rx, 256) && !gdma_addr_dma_ok(rx, 31));
    assert(gdma_can_use(rx, sram, 256) && !gdma_can_use(rx, tx, 256));
    gdma_psram2psram_ready = true;
    assert(gdma_can_use(rx, tx, 256));
    assert(!gdma_can_use(rx, (uint8_t *)rx + 32, 256));
    struct gdma_sg_item sg = { rx, 256 };
    assert(gdma_periph_start_sg(0, GDMA_DIR_RX, GDMA_PERI_SPI2, &sg, 1, true) == -EOPNOTSUPP);
    wb_count = inv_count = 0;
    bool called = false;
    assert(gdma_set_callback(0, GDMA_DIR_RX, rx_callback, &called) == 0);
    assert(gdma_periph_start(0, GDMA_PERI_SPI2, rx, 256, NULL, 0) == 0);
    assert(wb_count == 1 && inv_count == 1);
    *reg(GDMA_IN_INT_ST(0)) = BIT(1);
    gdma_rx_isr((void *)(uintptr_t)0);
    assert(called);
    assert(gdma_periph_wait(0, true, false) == 0 && inv_count == 2);
    assert(gdma_set_callback(0, GDMA_DIR_RX, NULL, NULL) == 0);
    puts("[PASS] GDMA PSRAM eligibility, P2P gate, and RX cache synchronization before callback");
}

static void test_wcl_readback(void)
{
    assert(wcl_address_readback(0x4038ff24, 0x4038ff24, false));
    assert(wcl_address_readback(0x4038ff24, 0x0038ff24, true));
    assert(!wcl_address_readback(0x4038ff24, 0x0038ff24, false));
    assert(!wcl_address_readback(0x4038ff24, 0x0038ff20, true));
    assert(!wcl_address_readback(0x4038ff24, 0, true));
    assert(!wcl_address_readback(0x42000000, 0x02000000, true));
    assert(!wcl_address_readback(0x40390581, 0x40390580, true));
    assert(!wcl_address_readback(0x40390581, 0x00390580, true));
    puts("[PASS] World 1 IRAM readback accepts only the v0.2 address encoding");
}

int main(void)
{
    test_wcl_readback();
    assert(wcl_direct_jump(0x403903f4, 0x40390581) == 0x006246u);
    assert(wcl_direct_jump(0x403903c0, 0x4038f980) == 0xfd6f06u);
    test_timer();
    test_dma_copy_teardown();
    test_dma();
    test_dma_periph_chain();
    test_psram_dma();
    return 0;
}
