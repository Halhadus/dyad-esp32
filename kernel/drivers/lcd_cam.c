/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/dev.h>
#include <dyad/gdma.h>
#include <dyad/irq.h>
#include <dyad/mm.h>
#include <dyad/power.h>
#include <dyad/simd.h>
#include <dyad/sync.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

struct lcd_cam_state {
    uint8_t mode;
    uint8_t bus_width;
    uint8_t csc_mode;
    uint8_t clk_div;
    uint8_t num_bufs;
    uint8_t active_buf;
    uint8_t pins_attached;
    bool    tx_busy;
    uint8_t tx_buf;
    uint16_t width, height;
    uint32_t fb_bytes;
    uint8_t *fb[3];
    int tx_ch;
    int rx_ch;
    uint32_t frames;
    uint32_t vsync_count;
    struct completion vsync_done;
    spinlock_t lock;
};

static struct mutex lc_io_lock;
static struct lcd_cam_state lc_st = { .tx_ch = -1, .rx_ch = -1, .lock = SPINLOCK_INIT };

static void __attribute__((section(".iram1.text"))) lcd_cam_isr(void *arg)
{
    (void)arg;
    uint32_t raw = REG_READ(LCD_CAM_LC_DMA_INT_RAW_REG);
    REG_WRITE(LCD_CAM_LC_DMA_INT_CLR_REG, raw);
    if (raw & BIT(0)) {
        lc_st.vsync_count++;
        comp_complete_all(&lc_st.vsync_done);
    }
}

static void lcd_tx_dma_done(int ch, enum gdma_dir dir, int status, void *arg)
{
    (void)arg;
    (void)gdma_set_callback(ch, dir, NULL, NULL);
    (void)gdma_periph_stop(ch, dir);
    pm_runtime_put(DYAD_PM_LCD_CAM);
    uint32_t f = spin_lock_irqsave(&lc_st.lock);
    lc_st.tx_busy = false;
    if (status == 0) lc_st.frames++;
    spin_unlock_irqrestore(&lc_st.lock, f);
    comp_complete_all(&lc_st.vsync_done);
}

static int lc_flush_tx(uint8_t buf_idx)
{
    if (buf_idx >= 3u || !lc_st.fb[buf_idx] || !lc_st.fb_bytes) return -EINVAL;
    if (lc_st.mode == 3) return -EINVAL;
    if (lc_st.fb_bytes > GDMA_MAX_TRANSFER) return -E2BIG;
    uint32_t f = spin_lock_irqsave(&lc_st.lock);
    if (lc_st.tx_busy) { spin_unlock_irqrestore(&lc_st.lock, f); return -EBUSY; }
    lc_st.tx_busy = true;
    lc_st.tx_buf = buf_idx;
    spin_unlock_irqrestore(&lc_st.lock, f);

    if (lc_st.tx_ch < 0) lc_st.tx_ch = gdma_alloc_tx_prio(12u);
    if (lc_st.tx_ch < 0) {
        f = spin_lock_irqsave(&lc_st.lock);
        lc_st.tx_busy = false;
        spin_unlock_irqrestore(&lc_st.lock, f);
        return -EBUSY;
    }
    size_t len = lc_st.fb_bytes;
    int r = pm_runtime_get(DYAD_PM_LCD_CAM);
    if (r < 0) {
        f = spin_lock_irqsave(&lc_st.lock);
        lc_st.tx_busy = false;
        spin_unlock_irqrestore(&lc_st.lock, f);
        return r;
    }
    (void)gdma_set_callback(lc_st.tx_ch, GDMA_DIR_TX, lcd_tx_dma_done, NULL);
    r = gdma_periph_start(lc_st.tx_ch, GDMA_PERI_LCDCAM, NULL, 0, lc_st.fb[buf_idx], len);
    if (r == 0) {
        REG_SET_BIT(LCD_CAM_LCD_USER_REG, BIT(27)); /* LCD_START */
        REG_SET_BIT(LCD_CAM_LC_DMA_INT_ENA_REG, BIT(0));
    } else {
        (void)gdma_set_callback(lc_st.tx_ch, GDMA_DIR_TX, NULL, NULL);
        pm_runtime_put(DYAD_PM_LCD_CAM);
        f = spin_lock_irqsave(&lc_st.lock);
        lc_st.tx_busy = false;
        spin_unlock_irqrestore(&lc_st.lock, f);
    }
    return r;
}

static bool lc_tx_busy(void)
{
    uint32_t f = spin_lock_irqsave(&lc_st.lock);
    bool busy = lc_st.tx_busy;
    spin_unlock_irqrestore(&lc_st.lock, f);
    return busy;
}

static int lc_set_cfg(const struct dyad_lcd_cam_cfg *c)
{
    if (!c || c->mode > 3 || (c->bus_width != 8 && c->bus_width != 16) || c->clk_div < 2)
        return -EINVAL;
    pm_runtime_get(DYAD_PM_LCD_CAM);
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN1_REG, SYSTEM_CLK_EN_LCD_CAM);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_LCD_CAM);
    memw();

    /* BIT(31)=CLK_EN, [30:29]=CLK_SEL=1 (XTAL/PLL), [5:0]=LCD_CLKCNT_N */
    uint32_t div = (c->clk_div > 63u) ? 63u : c->clk_div;
    REG_WRITE(LCD_CAM_LCD_CLOCK_REG, BIT(31) | (1u << 29) | div);
    if (c->mode == 3) {
        REG_WRITE(LCD_CAM_CAM_CTRL_REG, (1u << 29) | ((div & 0xffu) << 9) | BIT(0));
        if (c->bus_width == 16) REG_SET_BIT(LCD_CAM_CAM_CTRL1_REG, BIT(24)); /* CAM_2BYTE_EN */
        else REG_CLR_BIT(LCD_CAM_CAM_CTRL1_REG, BIT(24));
        REG_WRITE(LCD_CAM_CAM_RGB_YUV_REG, c->csc_mode ? (BIT(31) | BIT(30) | (((uint32_t)c->csc_mode & 3u) << 22)) : 0u);
    } else {
        uint32_t ctrl = (c->mode == 0) ? BIT(31) : 0u; /* LCD_RGB_MODE_EN */
        uint32_t user = BIT(24) | BIT(20);             /* LCD_DOUT | LCD_UPDATE */
        if (c->bus_width == 16) user |= BIT(23);       /* LCD_2BYTE_EN */
        REG_WRITE(LCD_CAM_LCD_CTRL_REG, ctrl);
        REG_WRITE(LCD_CAM_LCD_USER_REG, user);
        REG_WRITE(LCD_CAM_LCD_RGB_YUV_REG, c->csc_mode ? (BIT(31) | BIT(30) | (((uint32_t)c->csc_mode & 3u) << 22)) : 0u);
    }
    lc_st.mode = c->mode;
    lc_st.bus_width = c->bus_width;
    lc_st.csc_mode = c->csc_mode;
    lc_st.clk_div = c->clk_div;
    pm_runtime_put(DYAD_PM_LCD_CAM);
    return 0;
}

static int lc_set_timing(const struct dyad_lcd_timing *t)
{
    if (!t || !t->h_res || !t->v_res) return -EINVAL;
    const uint8_t ctrl_pins[] = { t->pclk_pin, t->hsync_pin, t->vsync_pin, t->de_pin };
    int rc = gpio_check_strap_pins(ctrl_pins, ARRAY_SIZE(ctrl_pins));
    if (rc < 0) return rc;
    size_t data_count = MIN((size_t)lc_st.bus_width, ARRAY_SIZE(t->data_pins));
    rc = gpio_check_strap_pins(t->data_pins, data_count);
    if (rc < 0) return rc;
    pm_runtime_get(DYAD_PM_LCD_CAM);
    uint32_t vt = (uint32_t)t->v_res + (uint32_t)t->vbp + (uint32_t)t->vsw + (uint32_t)t->vfp;
    uint32_t ht = (uint32_t)t->h_res + (uint32_t)t->hbp + (uint32_t)t->hsw + (uint32_t)t->hfp;
    /* LCD_CTRL_REG: VT_HEIGHT[30:21] | VA_HEIGHT[20:11] | HB_FRONT[10:0] */
    uint32_t c0 = (REG_READ(LCD_CAM_LCD_CTRL_REG) & BIT(31)) |
                  ((vt & 0x3ffu) << 21) | (((uint32_t)t->v_res & 0x3ffu) << 11) |
                  ((uint32_t)(t->hbp + t->hsw) & 0x7ffu);
    /* LCD_CTRL1_REG: HT_WIDTH[31:20] | HA_WIDTH[19:8] | VB_FRONT[7:0] */
    uint32_t c1 = ((ht & 0xfffu) << 20) | (((uint32_t)t->h_res & 0xfffu) << 8) |
                  ((uint32_t)(t->vbp + t->vsw) & 0xffu);
    /* LCD_CTRL2_REG: HSYNC_IDLE_POL=BIT(23) | DE_IDLE_POL=BIT(8) | VSYNC_IDLE_POL=BIT(7) */
    uint32_t c2 = ((uint32_t)(t->vsw & 0x7fu) << 0) | ((uint32_t)(t->hsw & 0x7fu) << 16);
    if (t->vsync_pol) c2 |= BIT(7);
    if (t->de_pol)    c2 |= BIT(8);
    if (t->hsync_pol) c2 |= BIT(23);
    REG_WRITE(LCD_CAM_LCD_CTRL_REG, c0);
    REG_WRITE(LCD_CAM_LCD_CTRL1_REG, c1);
    REG_WRITE(LCD_CAM_LCD_CTRL2_REG, c2);

    uint8_t routed = 0;
    if (t->pclk_pin != 0xff)  { if (lc_st.mode == 3) gpio_route_in(t->pclk_pin, SIG_CAM_PCLK_IN); else gpio_route_out(t->pclk_pin, SIG_LCD_PCLK_OUT); routed++; }
    if (t->hsync_pin != 0xff) { if (lc_st.mode == 3) gpio_route_in(t->hsync_pin, SIG_CAM_H_SYNC_IN); else gpio_route_out(t->hsync_pin, SIG_LCD_H_SYNC_OUT); routed++; }
    if (t->vsync_pin != 0xff) { if (lc_st.mode == 3) gpio_route_in(t->vsync_pin, SIG_CAM_V_SYNC_IN); else gpio_route_out(t->vsync_pin, SIG_LCD_V_SYNC_OUT); routed++; }
    if (t->de_pin != 0xff)    { if (lc_st.mode == 3) gpio_route_in(t->de_pin, SIG_CAM_H_ENABLE_IN); else gpio_route_out(t->de_pin, SIG_LCD_H_ENABLE_OUT); routed++; }
    for (size_t i = 0; i < data_count; i++) {
        if (t->data_pins[i] != 0xff) {
            if (lc_st.mode == 3) gpio_route_in(t->data_pins[i], SIG_CAM_DATA_IN0 + i);
            else gpio_route_out(t->data_pins[i], SIG_LCD_DATA_OUT0 + i);
            routed++;
        }
    }
    lc_st.width = t->h_res;
    lc_st.height = t->v_res;
    lc_st.pins_attached = routed;
    pm_runtime_put(DYAD_PM_LCD_CAM);
    return 0;
}

static int lc_alloc_fb(struct dyad_lcd_fb_info *fi)
{
    if (!fi || !fi->width || !fi->height || (fi->bpp != 8 && fi->bpp != 16 && fi->bpp != 24))
        return -EINVAL;
    uint64_t bytes64 = (uint64_t)fi->width * (uint64_t)fi->height * (uint64_t)(fi->bpp / 8u);
    if (bytes64 == 0u || bytes64 > 512u * 1024u) return -ENOMEM;
    size_t bytes = (size_t)bytes64;
    if (lc_tx_busy()) return -EBUSY;
    size_t alloc_sz = ALIGN_UP(bytes, 32u);
    uint32_t mflags = (alloc_sz <= 16384u) ? (MEM_INTERNAL | MEM_DMA | MEM_ZERO) : (MEM_PSRAM | MEM_ZERO);
    for (int i = 0; i < 3; i++) {
        if (lc_st.fb[i]) { kfree(lc_st.fb[i]); lc_st.fb[i] = NULL; }
    }
    uint8_t want = (fi->double_buf >= 2) ? 3u : (fi->double_buf ? 2u : 1u);
    uint8_t got = 0u;
    for (uint8_t i = 0; i < want; i++) {
        lc_st.fb[i] = kmemalign(32u, alloc_sz, mflags);
        if (!lc_st.fb[i]) break;
        got++;
    }
    if (!got) {
        lc_st.fb_bytes = 0;
        lc_st.num_bufs = 0;
        lc_st.active_buf = 0;
        return -ENOMEM;
    }
    lc_st.fb_bytes = (uint32_t)bytes;
    lc_st.num_bufs = got;
    lc_st.active_buf = 0;
    fi->stride = fi->width * (fi->bpp / 8u);
    fi->fb_bytes = (uint32_t)bytes;
    fi->double_buf = got > 1u ? (uint8_t)(got - 1u) : 0u;
    fi->active_buf = 0;
    return 0;
}

void lcd_convert_rgb565_to_gray(const uint16_t *src, uint8_t *dst, size_t pixels)
{
    simd_img_rgb565_to_gray(src, dst, pixels);
}

static ssize_t lc_write_locked(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)priv;
    if (!n) return 0;
    if (!buf || f->pos < 0) return -EINVAL;
    uint8_t *fb = lc_st.fb[lc_st.active_buf];
    if (!fb || !lc_st.fb_bytes || f->pos >= (off_t)lc_st.fb_bytes) return 0;
    uint32_t irq = spin_lock_irqsave(&lc_st.lock);
    bool busy = lc_st.tx_busy && lc_st.tx_buf == lc_st.active_buf;
    spin_unlock_irqrestore(&lc_st.lock, irq);
    if (busy) return -EBUSY;
    size_t cp = MIN(n, (size_t)(lc_st.fb_bytes - (uint32_t)f->pos));
    memcpy(fb + f->pos, buf, cp);
    f->pos += (off_t)cp;
    return (ssize_t)cp;
}

static ssize_t lc_read_locked(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (!n) return 0;
    if (!buf || f->pos < 0) return -EINVAL;
    uint8_t *fb = lc_st.fb[lc_st.active_buf];
    if (!fb || !lc_st.fb_bytes) {
        if (f->pos > 0) return 0;
        int l = snprintf(buf, n, "mode=%u width=%u height=%u pins=%u bufs=%u fb=%u frames=%u vsync=%u\n",
                         (unsigned)lc_st.mode, (unsigned)lc_st.width, (unsigned)lc_st.height,
                         (unsigned)lc_st.pins_attached, (unsigned)lc_st.num_bufs,
                         (unsigned)lc_st.fb_bytes, (unsigned)lc_st.frames,
                         (unsigned)lc_st.vsync_count);
        l = (int)MIN((size_t)l, n ? n - 1 : 0);
        f->pos += l;
        return l;
    }
    if (f->pos >= (off_t)lc_st.fb_bytes) return 0;
    size_t cp = MIN(n, (size_t)(lc_st.fb_bytes - (uint32_t)f->pos));
    memcpy(buf, fb + f->pos, cp);
    f->pos += (off_t)cp;
    return (ssize_t)cp;
}

static int lc_swap_fb(void)
{
    uint8_t front = lc_st.active_buf;
    if (!lc_st.fb[front]) return -EINVAL;
    if (lc_st.mode != 3) {
        int r = lc_flush_tx(front);
        if (r < 0) return r;
    }
    if (lc_st.num_bufs > 1u)
        lc_st.active_buf = (uint8_t)((front + 1u) % lc_st.num_bufs);
    return 0;
}

static XIP_TEXT int lc_ioctl_locked(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_LCD_CAM_CFG && arg) return lc_tx_busy() ? -EBUSY : lc_set_cfg(arg);
    if (cmd == DYAD_LCD_SET_TIMING && arg) {
        if (lc_tx_busy()) return -EBUSY;
        extern int disp_validate_timing(const void *t, uint32_t *refresh_mhz_out);
        const struct dyad_lcd_timing *tm = arg;
        struct { uint16_t w, h, hbp, hfp, hsw, vbp, vfp, vsw; uint32_t pclk_hz; } dt = {
            .w = tm->h_res, .h = tm->v_res,
            .hbp = tm->hbp, .hfp = tm->hfp, .hsw = tm->hsw,
            .vbp = tm->vbp, .vfp = tm->vfp, .vsw = tm->vsw,
            .pclk_hz = 10000000u
        };
        uint32_t refresh_mhz = 0;
        if (tm->h_res && tm->v_res && disp_validate_timing(&dt, &refresh_mhz) < 0)
            return -EINVAL;
        return lc_set_timing(arg);
    }
    if (cmd == DYAD_LCD_ALLOC_FB && arg) {
        extern int fb_desc_validate(const void *d);
        extern int fb_psram_bw_admit(uint32_t width, uint32_t height, uint8_t bpp, uint32_t fps, uint32_t avail_kbps);
        const struct dyad_lcd_fb_info *fi = arg;
        struct { uint32_t buf_id; uint16_t width, height, stride; uint8_t bpp, fmt; uint32_t frame_seq, missed_frames; uint64_t start_ts_us, end_ts_us; } fd = {
            .width = (uint16_t)fi->width, .height = (uint16_t)fi->height,
            .stride = (uint16_t)fi->stride, .bpp = (uint8_t)fi->bpp
        };
        if (fi->stride && fb_desc_validate(&fd) < 0) return -EINVAL;
        if (fi->width && fi->height && fi->bpp &&
            fb_psram_bw_admit(fi->width, fi->height, (uint8_t)fi->bpp, 30u, 320000u) < 0)
            return -ENOSPC;
        return lc_alloc_fb(arg);
    }
    if (cmd == DYAD_LCD_SWAP_FB) return lc_swap_fb();
    if (cmd == DYAD_CAM_CAPTURE && arg) {
        if (lc_st.mode != 3 || !lc_st.fb[0]) return -EINVAL;
        uint32_t req = *(const uint32_t *)arg;
        size_t len = req;
        if (len == 0 || len > lc_st.fb_bytes) return -EINVAL;
        if (len > GDMA_MAX_TRANSFER) return -E2BIG;
        if (lc_st.rx_ch < 0) lc_st.rx_ch = gdma_alloc_rx_prio(10u);
        if (lc_st.rx_ch < 0) return -EBUSY;
        int pr = pm_runtime_get(DYAD_PM_LCD_CAM);
        if (pr < 0) return pr;
        REG_WRITE(LCD_CAM_CAM_CTRL1_REG, (REG_READ(LCD_CAM_CAM_CTRL1_REG) & ~0xffffu) | ((uint32_t)(len - 1u) & 0xffffu));
        REG_SET_BIT(LCD_CAM_CAM_CTRL_REG, BIT(4)); /* CAM_UPDATE */
        memw();
        int r = gdma_periph_start(lc_st.rx_ch, GDMA_PERI_LCDCAM, lc_st.fb[lc_st.active_buf], len, NULL, 0);
        if (r == 0) {
            REG_SET_BIT(LCD_CAM_CAM_CTRL1_REG, BIT(29)); /* CAM_START */
            memw();
            r = gdma_periph_wait(lc_st.rx_ch, true, false);
            REG_CLR_BIT(LCD_CAM_CAM_CTRL1_REG, BIT(29));
        }
        pm_runtime_put(DYAD_PM_LCD_CAM);
        if (r == 0) {
            lc_st.frames++;
            if (lc_st.num_bufs > 1u)
                lc_st.active_buf = (uint8_t)((lc_st.active_buf + 1u) % lc_st.num_bufs);
        }
        return r;
    }
    if (cmd == DYAD_PERIPH_CAPS && arg) {
        struct dyad_periph_caps *c = arg;
        memset(c, 0, sizeof(*c));
        strlcpy(c->name, "lcd_cam", sizeof(c->name));
        c->base = DR_LCD_CAM_BASE;
        c->irq_source = ETS_LCD_CAM_INTR_SOURCE;
        c->clock_ready = 1;
        c->pin_attached = lc_st.pins_attached;
        return 0;
    }
    return -ENOTTY;
}

static ssize_t lc_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    int rc = mutex_lock_timeout(&lc_io_lock, 0);
    if (rc < 0) return rc;
    ssize_t r = lc_write_locked(priv, f, buf, n);
    mutex_unlock(&lc_io_lock);
    return r;
}

static ssize_t lc_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    int rc = mutex_lock_timeout(&lc_io_lock, 0);
    if (rc < 0) return rc;
    ssize_t r = lc_read_locked(priv, f, buf, n);
    mutex_unlock(&lc_io_lock);
    return r;
}

static int lc_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    int rc = mutex_lock_timeout(&lc_io_lock, 0);
    if (rc < 0) return rc;
    int r = lc_ioctl_locked(priv, f, cmd, arg);
    mutex_unlock(&lc_io_lock);
    return r;
}

static const struct dev_ops lc_ops = { .read = lc_read, .write = lc_write, .ioctl = lc_ioctl };
static int lc_dev_init(void)
{
    mutex_init_named(&lc_io_lock, "lcd_cam", false, 0);
    comp_init(&lc_st.vsync_done);
    (void)irq_attach_ex(0, ETS_LCD_CAM_INTR_SOURCE, CPU_INT_PERIPH_LO, "lcd_cam", lcd_cam_isr, NULL, NULL);
    return dev_register("lcd_cam", &lc_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(lc_dev_init);
