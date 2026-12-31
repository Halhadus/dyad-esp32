/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <dyad/kernel.h>
#include "../kernel/arch/xtensa/regs.h"

static uint32_t regs[0xd0000 / sizeof(uint32_t)];
static uint32_t *reg(uint32_t addr)
{
    assert(addr >= 0x60000000 && addr < 0x600d0000 && !(addr & 3));
    return &regs[(addr - 0x60000000) / 4];
}
#undef REG_READ
#undef REG_WRITE
#undef REG_SET_BIT
#undef REG_CLR_BIT
#define REG_READ(addr) (*reg(addr))
#define REG_WRITE(addr, val) (*reg(addr) = (val))
#define REG_SET_BIT(addr, bits) (*reg(addr) |= (bits))
#define REG_CLR_BIT(addr, bits) (*reg(addr) &= ~(bits))
#include "../kernel/drivers/lcd_cam.c"

static unsigned refs, stops;
static bool fail_start, fail_alloc;
static size_t tx_len;
static gdma_done_cb_t callback;
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t flags) {}
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { return __sync_lock_test_and_set(p, v); }
int pm_runtime_get(unsigned id) { assert(id == DYAD_PM_LCD_CAM); refs++; return 0; }
void pm_runtime_put(unsigned id) { assert(id == DYAD_PM_LCD_CAM && refs); refs--; }
void comp_complete_all(struct completion *c) { c->done = 1; }
int gdma_alloc_tx_prio(uint8_t prio) { return 0; }
int gdma_set_callback(int ch, enum gdma_dir dir, gdma_done_cb_t cb, void *arg)
{
    assert(ch == 0 && dir == GDMA_DIR_TX);
    callback = cb;
    return 0;
}
int gdma_periph_start(int ch, uint32_t peri, void *rx, size_t rn, const void *tx, size_t tn)
{
    assert(ch == 0 && peri == GDMA_PERI_LCDCAM && !rx && !rn && tx && refs == 1 && callback);
    if (fail_start) return -EIO;
    tx_len = tn;
    return 0;
}
int gdma_periph_stop(int ch, enum gdma_dir dir) { assert(ch == 0 && dir == GDMA_DIR_TX); stops++; return 0; }
void *kmemalign(size_t align, size_t n, uint32_t flags) { return fail_alloc ? NULL : calloc(1, n); }
void kfree(void *p) { free(p); }

int main(void)
{
    struct dyad_lcd_fb_info fi = { .width = 128, .height = 64, .bpp = 16, .double_buf = 1 };
    assert(lc_alloc_fb(&fi) == 0 && lc_st.num_bufs == 2 && lc_st.fb_bytes == 16384);
    fail_start = true;
    assert(lc_swap_fb() == -EIO && lc_st.active_buf == 0 && !refs && !lc_st.tx_busy && !callback);
    fail_start = false;
    assert(lc_swap_fb() == 0 && tx_len == 16384 && refs == 1 && lc_st.active_buf == 1);
    assert(lc_swap_fb() == -EBUSY && lc_st.active_buf == 1);
    assert(lc_alloc_fb(&fi) == -EBUSY);
    struct vfs_file f = {0};
    assert(lc_write_locked(NULL, &f, "x", 1) == 1);
    lc_st.active_buf = 0;
    assert(lc_write_locked(NULL, &f, "y", 1) == -EBUSY);
    callback(0, GDMA_DIR_TX, 0, NULL);
    assert(!lc_st.tx_busy && lc_st.frames == 1 && stops == 1 && !refs && !callback);
    lc_st.fb_bytes = GDMA_MAX_TRANSFER + 1;
    assert(lc_swap_fb() == -E2BIG && lc_st.active_buf == 0 && !refs);
    fail_alloc = true;
    assert(lc_alloc_fb(&fi) == -ENOMEM && !lc_st.fb_bytes && !lc_st.num_bufs && !lc_st.fb[0]);
    puts("[PASS] LCD framebuffer bounds, full DMA submission, busy protection, error propagation and PM cleanup");
}
