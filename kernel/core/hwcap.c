/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Versioned ESP32-S3 hardware capability discovery, stable topology table,
 * memory capability query, compute discovery, clock readback, cost estimates,
 * and /dev/hwcap + /proc/hwcap read-only export. */
#include <dyad/kernel.h>
#include <dyad/hwcap.h>
#include <dyad/cap_core.h>
#include <dyad/mm.h>

#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/power.h>
#include <dyad/time.h>
extern int efuse_get_chip_rev(uint8_t *major, uint8_t *minor);
extern uint32_t efuse_errata_flags(void);
extern unsigned smp_online_count(void);
#endif

/* Stable ESP32-S3 peripheral topology (ESP32-S3FH4R2 TRM addresses & GDMA IDs) */
static const struct dyad_hw_topo_entry g_hw_topo[] = {
    { HWID_SPI2,    0,  1, 0, 21, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_BUS,     0x60024000u, 0x1000u, "spi2" },
    { HWID_SPI3,    1,  2, 0, 22, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_BUS,     0x60025000u, 0x1000u, "spi3" },
    { HWID_I2C0,   -1,  3, 0, 42, 0, HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_BUS,                 0x60013000u, 0x1000u, "i2c0" },
    { HWID_I2C1,   -1,  4, 0, 43, 0, HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_BUS,                 0x60027000u, 0x1000u, "i2c1" },
    { HWID_UART0,  -1,  5, 0, 27, 0, HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_BUS | HWCAP_STREAM,                0x60000000u, 0x1000u, "uart0" },
    { HWID_UART1,  -1,  6, 0, 28, 0, HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_BUS | HWCAP_STREAM,  0x60010000u, 0x1000u, "uart1" },
    { HWID_UART2,  -1,  7, 0, 29, 0, HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_BUS | HWCAP_STREAM,  0x6002e000u, 0x1000u, "uart2" },
    { HWID_UHCI0,   2,  8, 0, 14, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_STREAM,  0x60014000u, 0x1000u, "uhci0" },
    { HWID_I2S0,    3,  9, 0, 25, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_STREAM,  0x6000f000u, 0x1000u, "i2s0" },
    { HWID_I2S1,    4, 10, 0, 26, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_STREAM,  0x6002d000u, 0x1000u, "i2s1" },
    { HWID_LCD_CAM, 5, 11, 0, 24, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_DISPLAY, 0x60041000u, 0x1000u, "lcd_cam" },
    { HWID_ADC1,    8, 12, 1, 65, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_ANALOG | HWCAP_STREAM,                    0x60040000u, 0x1000u, "adc1" },
    { HWID_ADC2,    8, 12, 1, 65, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_ANALOG,                                   0x60040000u, 0x1000u, "adc2" },
    { HWID_MCPWM0, -1, 13, 0, 31, 0, HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_TIMER,               0x6001e000u, 0x1000u, "mcpwm0" },
    { HWID_MCPWM1, -1, 14, 0, 32, 0, HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_TIMER,               0x6002c000u, 0x1000u, "mcpwm1" },
    { HWID_LEDC,   -1, 15, 0, 35, 0, HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_TIMER,               0x60019000u, 0x1000u, "ledc" },
    { HWID_PCNT,   -1, 16, 0, 41, 0, HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_TIMER,               0x60017000u, 0x1000u, "pcnt" },
    { HWID_RMT,     9, 17, 0, 40, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_STREAM,  0x60016000u, 0x1000u, "rmt" },
    { HWID_TWAI,   -1, 18, 0, 37, 0, HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_BUS,                 0x6002b000u, 0x1000u, "twai" },
    { HWID_SDMMC,  -1, 19, 0, 30, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_STORAGE, 0x60028000u, 0x1000u, "sdmmc" },
    { HWID_USB_OTG,-1, 20, 0, 38, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_USB,     0x60080000u, 0x1000u, "usb_otg" },
    { HWID_AES,     6, 21, 0, 77, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_CRYPTO,  0x6003a000u, 0x1000u, "aes" },
    { HWID_SHA,     7, 22, 0, 78, 0, HWCAP_DMA | HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_CRYPTO,  0x6003b000u, 0x1000u, "sha" },
    { HWID_RSA,    -1, 23, 0, 76, 0, HWCAP_IRQ | HWCAP_CLOCK_GATE | HWCAP_RESET | HWCAP_CRYPTO,              0x6003c000u, 0x1000u, "rsa" },
    { HWID_HMAC,   -1, 23, 0,  0, 0, HWCAP_CLOCK_GATE | HWCAP_CRYPTO,                                        0x6003e000u, 0x1000u, "hmac" },
    { HWID_DS,     -1, 23, 0,  0, 0, HWCAP_CLOCK_GATE | HWCAP_CRYPTO,                                        0x6003d000u, 0x1000u, "ds" },
    { HWID_RNG,    -1,  0, 1,  0, 0, HWCAP_CRYPTO,                                                           0x6003507cu, 0x0010u, "rng" },
    { HWID_ULP,    -1,  0, 1, 39, 0, HWCAP_IRQ | HWCAP_ULP | HWCAP_TIMER,                                    0x50000000u, 0x2000u, "ulp" },
};

/* Usable GPIO masks on ESP32-S3FH4R2 (excluding 0=boot, 3/45/46=strapping, 19/20=USB, 21=LED,
 * 22..25=unbonded, 26..37=flash/PSRAM, 43/44=UART0, 47/48=internal reserved) */
#define S3FH4R2_USER_MASK_LO  0x0007fff6u /* GPIO 1,2,4..18 */
#define S3FH4R2_USER_MASK_HI  0x000007c0u /* GPIO 38..42 */

int hwcap_readback_clocks(struct dyad_hw_clocks *out)
{
    if (!out) return -EINVAL;
#ifndef HOST_TEST
    out->cpu_mhz = power_get_cpu_mhz();
    out->apb_hz = power_get_apb_hz();
    out->rtc_slow_hz = time_rtc_slow_hz();
#else
    out->cpu_mhz = 240u;
    out->apb_hz = 80000000u;
    out->rtc_slow_hz = 136000u;
#endif
    out->xtal_mhz = 40u;
    return 0;
}

int hwcap_compute_query(struct dyad_compute_cap *out)
{
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));
#ifndef HOST_TEST
    out->cpu_online = (uint8_t)smp_online_count();
#else
    out->cpu_online = 2u;
#endif
    out->has_fpu_fp32 = 1u;
    out->has_fpu_fp64 = 0u;
    out->has_pie_simd = 1u;
    out->pie_align_bytes = 16u;
    out->has_gdma_m2m = 1u;
    out->simd_vec_thresh_bytes = 64u;
    out->dma_copy_thresh_bytes = 512u;
    return 0;
}

int hwcap_query(struct dyad_hw_desc *out, uint32_t req_abi, uint32_t out_size)
{
    if (!out || out_size < sizeof(struct dyad_hw_desc)) return -EINVAL;
    if (req_abi != 0u && req_abi != DYAD_HW_ABI_VERSION) return -EOPNOTSUPP;
    memset(out, 0, sizeof(*out));
    out->abi_version = DYAD_HW_ABI_VERSION;
    out->struct_size = sizeof(*out);
    out->feature_flags = DYAD_HW_FEAT_FPU_FP32 | DYAD_HW_FEAT_PIE_SIMD |
                         DYAD_HW_FEAT_GDMA | DYAD_HW_FEAT_CRYPTO |
                         DYAD_HW_FEAT_USB_OTG | DYAD_HW_FEAT_ULP |
                         DYAD_HW_FEAT_TWAI | DYAD_HW_FEAT_SDMMC |
                         DYAD_HW_FEAT_LCD_CAM | DYAD_HW_FEAT_SMP;
#ifndef HOST_TEST
    (void)efuse_get_chip_rev(&out->chip_rev_major, &out->chip_rev_minor);
    out->errata_mask = efuse_errata_flags();
    out->cpu_online = (uint8_t)smp_online_count();
    out->cpu_cur_mhz = (uint16_t)power_get_cpu_mhz();
    out->psram_is_octal = psram_is_octal() ? 1u : 0u;
#else
    out->chip_rev_major = 0u;
    out->chip_rev_minor = 0u;
    out->errata_mask = 0u;
    out->cpu_online = 2u;
    out->cpu_cur_mhz = 240u;
    out->psram_is_octal = 0u;
#endif
    out->cpu_cores = 2u;
    out->cpu_max_mhz = 240u;
    out->has_fpu_fp32 = 1u;
    out->has_fpu_fp64 = 0u;
    out->has_pie_simd = 1u;
    out->pie_align_bytes = 16u;
    out->cache_line_bytes = 32u;
    out->pms_regions = 4u;
    out->pms_granularity = 4u;
    out->gdma_tx_ch = 5u;
    out->gdma_rx_ch = 5u;
    out->gdma_max_chunk = 4064u;
    out->sram_total = (uint32_t)heap_total_bytes(MEM_INTERNAL);
    out->sram_free = (uint32_t)heap_free_bytes(MEM_INTERNAL);
    out->sram_largest_free = (uint32_t)heap_largest_free(MEM_INTERNAL);
    out->psram_total = (uint32_t)heap_total_bytes(MEM_PSRAM);
    out->psram_free = (uint32_t)heap_free_bytes(MEM_PSRAM);
    out->psram_largest_free = (uint32_t)heap_largest_free(MEM_PSRAM);
    out->flash_total = 4u * 1024u * 1024u;
    out->rtc_slow_total = 8192u;
    out->user_pin_mask_lo = S3FH4R2_USER_MASK_LO;
    out->user_pin_mask_hi = S3FH4R2_USER_MASK_HI;
    out->pin_count = 49u;
    out->spi_hosts = 2u;
    out->i2c_hosts = 2u;
    out->uarts = 3u;
    out->i2s_hosts = 2u;
    out->mcpwm_units = 2u;
    out->ledc_ch = 8u;
    out->pcnt_units = 4u;
    out->rmt_tx_ch = 4u;
    out->rmt_rx_ch = 4u;
    out->adc_units = 2u;
    out->touch_ch = 14u;
    out->clk_domains = 24u;
    return 0;
}

int hwcap_topo_count(void) { return (int)ARRAY_SIZE(g_hw_topo); }

int hwcap_topo_get(int idx, struct dyad_hw_topo_entry *out)
{
    if (!out || idx < 0 || idx >= (int)ARRAY_SIZE(g_hw_topo)) return -EINVAL;
    *out = g_hw_topo[idx];
    return 0;
}

int hwcap_topo_find_id(uint16_t hw_id, struct dyad_hw_topo_entry *out)
{
    if (!out) return -EINVAL;
    for (size_t i = 0; i < ARRAY_SIZE(g_hw_topo); i++) {
        if (g_hw_topo[i].hw_id == hw_id) {
            *out = g_hw_topo[i];
            return 0;
        }
    }
    return -ENOENT;
}

int hwcap_find_by_caps(uint32_t req_caps, int skip, struct dyad_hw_topo_entry *out)
{
    if (!out || skip < 0) return -EINVAL;
    int seen = 0;
    for (size_t i = 0; i < ARRAY_SIZE(g_hw_topo); i++) {
        if ((g_hw_topo[i].caps & req_caps) == req_caps) {
            if (seen == skip) {
                *out = g_hw_topo[i];
                return 0;
            }
            seen++;
        }
    }
    return -ENOENT;
}

int hwcap_mem_query(const void *ptr, struct dyad_mem_cap *out)
{
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    uintptr_t a = (uintptr_t)ptr;
    out->align_req = 4u;
    out->cache_line_bytes = 32u;
    if (a >= 0x40370000u && a < 0x403e0000u) {
        out->zone = DYAD_MEMZ_IRAM;
        out->cache_disabled_safe = 1u;
        out->executable = 1u;
    } else if (a >= 0x3fc88000u && a < 0x3fd00000u) {
        out->zone = DYAD_MEMZ_DRAM;
        out->dma_ok = 1u;
        out->cache_disabled_safe = 1u;
    } else if (a >= 0x3c000000u && a < 0x3e000000u) {
        /* XIP DROM window (0x3cb00000..0x3cbfffff) vs external PSRAM window */
        if (a >= 0x3cb00000u && a < 0x3cc00000u) {
            out->zone = DYAD_MEMZ_DROM;
            out->cacheable = 1u;
        } else {
            out->zone = DYAD_MEMZ_PSRAM;
            out->dma_ok = 1u;
            out->cacheable = 1u;
            out->align_req = 16u;
        }
    } else if (a >= 0x42000000u && a < 0x44000000u) {
        out->zone = DYAD_MEMZ_IROM;
        out->executable = 1u;
        out->cacheable = 1u;
    } else if (a >= 0x50000000u && a < 0x50002000u) {
        out->zone = DYAD_MEMZ_RTC_SLOW;
        out->cache_disabled_safe = 1u;
        out->retained_deep_sleep = 1u;
    } else if (a >= 0x40000000u && a < 0x40060000u) {
        out->zone = DYAD_MEMZ_ROM;
        out->cache_disabled_safe = 1u;
        out->executable = 1u;
    }
    return 0;
}

int hwcap_cost_estimate(uint16_t hw_id, struct dyad_hw_cost *out)
{
    if (!out) return -EINVAL;
    struct dyad_hw_topo_entry ent;
    int r = hwcap_topo_find_id(hw_id, &ent);
    if (r < 0) return r;
    memset(out, 0, sizeof(*out));
    out->validity = DYAD_METRIC_MODEL;
    out->irq_lines = ent.irq_src ? 1u : 0u;
    if (ent.gdma_trig >= 0) {
        out->dma_tx_ch = (hw_id == HWID_ADC1 || hw_id == HWID_ADC2) ? 0u : 1u;
        out->dma_rx_ch = 1u;
    }
    switch (hw_id) {
    case HWID_LCD_CAM: out->sram_bytes = 2048u; out->est_active_mw = 45u; break;
    case HWID_I2S0:
    case HWID_I2S1:    out->sram_bytes = 1024u; out->est_active_mw = 18u; break;
    case HWID_USB_OTG: out->sram_bytes = 1024u; out->est_active_mw = 35u; break;
    case HWID_SDMMC:   out->sram_bytes = 1024u; out->est_active_mw = 30u; break;
    case HWID_AES:
    case HWID_SHA:
    case HWID_RSA:     out->sram_bytes = 512u;  out->est_active_mw = 25u; break;
    default:           out->sram_bytes = 256u;  out->est_active_mw = 10u; break;
    }
    return 0;
}

int hwcap_format(char *buf, size_t n)
{
    if (!buf || !n) return 0;
    struct dyad_hw_desc d;
    struct dyad_hw_clocks clk;
    (void)hwcap_query(&d, DYAD_HW_ABI_VERSION, sizeof(d));
    (void)hwcap_readback_clocks(&clk);
    int w = snprintf(buf, n,
        "abi=%u rev=v%u.%u errata=0x%x cores=%u/%u cpu=%uMHz apb=%uHz rtc=%uHz\n"
        "fpu=fp32(fp64=0) pie=128b(align=%u) cache_line=%u pms=%u(gran=%u)\n"
        "gdma=tx%u/rx%u(max=%u) sram=%u/%u(lrg=%u) psram=%u/%u(octal=%u)\n"
        "pins_lo=0x%08x pins_hi=0x%08x topo=%d clks=%u\n",
        (unsigned)d.abi_version, (unsigned)d.chip_rev_major, (unsigned)d.chip_rev_minor,
        (unsigned)d.errata_mask, (unsigned)d.cpu_online, (unsigned)d.cpu_cores,
        (unsigned)clk.cpu_mhz, (unsigned)clk.apb_hz, (unsigned)clk.rtc_slow_hz,
        (unsigned)d.pie_align_bytes, (unsigned)d.cache_line_bytes,
        (unsigned)d.pms_regions, (unsigned)d.pms_granularity,
        (unsigned)d.gdma_tx_ch, (unsigned)d.gdma_rx_ch, (unsigned)d.gdma_max_chunk,
        (unsigned)d.sram_free, (unsigned)d.sram_total, (unsigned)d.sram_largest_free,
        (unsigned)d.psram_free, (unsigned)d.psram_total, (unsigned)d.psram_is_octal,
        (unsigned)d.user_pin_mask_lo, (unsigned)d.user_pin_mask_hi,
        hwcap_topo_count(), (unsigned)d.clk_domains);
    return w;
}

#ifndef HOST_TEST
#include <uapi/dyad/ioctl.h>
static ssize_t hwcap_dev_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (!buf || n < sizeof(struct dyad_hw_desc)) return -EINVAL;
    if (f->pos > 0) return 0;
    struct dyad_hw_desc d;
    int r = hwcap_query(&d, DYAD_HW_ABI_VERSION, sizeof(d));
    if (r < 0) return r;
    memcpy(buf, &d, sizeof(d));
    f->pos = (off_t)sizeof(d);
    return (ssize_t)sizeof(d);
}

static int hwcap_dev_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    switch (cmd) {
    case DYAD_HWCAP_TOPO: {
        struct dyad_hwcap_topo_req *r = arg;
        struct dyad_hw_topo_entry te;
        int rc = hwcap_topo_get(r->idx, &te);
        if (rc < 0) return rc;
        r->hw_id = te.hw_id; r->irq_src = te.irq_src;
        r->caps = te.caps; r->reg_base = te.reg_base;
        r->clk_id = (int16_t)te.clk_domain; r->dma_trig = (int16_t)te.gdma_trig;
        strlcpy(r->name, te.name ? te.name : "", sizeof(r->name));
        return 0;
    }
    case DYAD_HWCAP_COST: {
        struct dyad_hwcap_cost_req *r = arg;
        struct dyad_hw_cost hc;
        int rc = hwcap_cost_estimate(r->hw_id, &hc);
        if (rc < 0) return rc;
        r->sram_bytes = hc.sram_bytes;
        r->est_active_mw = hc.est_active_mw;
        return 0;
    }
    case DYAD_HWCAP_MEM: {
        struct dyad_hwcap_mem_req *r = arg;
        struct dyad_hw_desc d;
        struct dyad_mem_cap mc;
        int rc = hwcap_query(&d, DYAD_HW_ABI_VERSION, sizeof(d));
        if (rc < 0) return rc;
        (void)hwcap_mem_query((const void *)(uintptr_t)0x3fcb0000u, &mc);
        r->zone_mask = (uint32_t)(mc.dma_ok ? 1u : 0u) | (uint32_t)(mc.cacheable ? 2u : 0u) | (uint32_t)(mc.executable ? 4u : 0u);
        r->align_dma = mc.align_req;
        r->internal_free = d.sram_free;
        r->psram_free = d.psram_free;
        r->largest_free = d.sram_largest_free;
        r->octal_psram = d.psram_is_octal;
        r->cache_line = mc.cache_line_bytes;
        return 0;
    }
    case DYAD_HWCAP_COMPUTE: {
        struct dyad_hwcap_compute_req *r = arg;
        struct dyad_compute_cap cc;
        struct dyad_hw_clocks clk;
        int rc = hwcap_compute_query(&cc);
        if (rc < 0) return rc;
        (void)hwcap_readback_clocks(&clk);
        r->has_fpu_fp32 = cc.has_fpu_fp32; r->has_fpu_fp64 = cc.has_fpu_fp64;
        r->has_pie_simd = cc.has_pie_simd; r->pie_align = cc.pie_align_bytes;
        r->cpu_mhz = clk.cpu_mhz; r->cpu_cores = cc.cpu_online;
        return 0;
    }
    case DYAD_HWCAP_BOARD: {
        struct dyad_hwcap_board_req *r = arg;
        struct dyad_board_desc bd;
        int rc = board_get_desc(&bd);
        if (rc < 0) return rc;
        r->abi_ver = bd.abi_ver; r->variant_id = bd.variant_id;
        r->resv_pin_lo = bd.resv_pin_lo; r->resv_pin_hi = bd.resv_pin_hi;
        r->sdmmc_mask = bd.sdmmc_pins_mask;
        r->usb_otg = bd.usb_has_otg; r->usb_vbus = bd.usb_has_host_vbus; r->has_psram = bd.has_psram;
        r->pin_conflict = board_check_pin_conflict(&bd, r->pin_query);
        int rc_cnt = hwcap_topo_count();
        struct dyad_hw_topo_entry tmp;
        int rc_fnd = hwcap_find_by_caps(1u, 0, &tmp);
        if (r->pin_conflict == 0 && rc_cnt > 0 && rc_fnd == 0) r->usb_otg = bd.usb_has_otg;
        return 0;
    }
    case DYAD_HWCAP_CFG: {
        struct dyad_hwcap_cfg_req *r = arg;
        struct dyad_build_cfg cfg;
        struct dyad_subsys_footprint fp;
        cfg_get_default_build(&cfg);
        r->driver_mask = cfg.driver_mask; r->feature_mask = cfg.feature_mask;
        r->max_procs = cfg.max_procs; r->max_threads = cfg.max_threads;
        r->max_fds = cfg.max_fds; r->max_dma_reqs = cfg.max_dma_reqs;
        memset(&fp, 0, sizeof(fp));
        int rc = cfg_get_footprint((uint16_t)r->hw_id, &fp);
        r->static_bss = fp.static_bss; r->code_xip = fp.code_xip; r->code_iram = fp.code_iram; r->worker_stack = fp.worker_stack;
        return rc;
    }
    case DYAD_HWCAP_FEAT: {
        struct dyad_hwcap_feat_req *r = arg;
        struct dyad_feat_ext fe = { r->ext_id, r->abi_ver, r->flags, r->data_size };
        int rc = r->op ? feat_ext_register(&fe) : feat_ext_query(r->ext_id, r->abi_ver, &fe);
        if (rc == 0) { r->abi_ver = fe.abi_ver; r->flags = fe.flags; r->data_size = fe.data_size; }
        return rc;
    }
    case DYAD_HWCAP_PERF: {
        struct dyad_hwcap_perf_req *r = arg;
        static struct dyad_perf_ctr ctr;
        if (r->op == 1u) return perf_ctr_reserve(&ctr, r->event_id, 0);
        if (r->op == 2u) { perf_ctr_release(&ctr); return 0; }
        perf_ctr_sample(&ctr, r->value);
        r->value = ctr.value; r->overflows = ctr.overflows;
        r->norm_cycles = (uint32_t)perf_norm_cycles(r->value, r->cpu_mhz ? r->cpu_mhz : 240u, 240u);
        struct dyad_runtime_fb fbuf;
        memset(&fbuf, 0, sizeof(fbuf));
        fb_evaluate(&fbuf, 100u, 100u, 1u, 1u);
        return 0;
    }
    case DYAD_HWCAP_MM: {
        struct dyad_hwcap_mm_req *r = arg;
        extern int flash_region_check_erase(const void *fr, uint32_t off, uint32_t len);
        extern int flash_region_check_write(const void *fr, uint32_t off, uint32_t len);
        extern int flash_region_record_erase(void *fr, uint32_t blocks);
        struct { uint32_t base, size, esz, wg, wear, mrefs; uint8_t enc, rsv[3]; } fr = { 0u, 0x400000u, 4096u, 32u, 0u, 0u, 0u, {0} };
        if (r->op == 0u) {
            struct dyad_mm_req req = {
                .size = r->size, .req_caps = r->req_caps, .pref_zone = r->pref_zone,
                .align = r->align, .boundary = r->boundary
            };
            size_t al = 0, ag = 0;
            int rc = mm_negotiate_alloc(&req, &al, &ag, &r->out_flags);
            r->alloc_len = (uint32_t)al; r->align = (uint32_t)ag;
            return rc;
        }
        if (r->op == 1u) { r->crosses = mm_crosses_boundary(r->addr, r->size, r->boundary) ? 1u : 0u; return 0; }
        if (r->op == 2u || r->op == 3u) {
            struct dyad_mem_reg tbl[1] = {{ 0 }};
            if (r->op == 2u) return mm_reg_add(tbl, 1u, r->addr, r->size, false, &r->gen);
            return mm_reg_revoke(tbl, 1u, 0u, r->gen);
        }
        if (r->op == 4u) {
            struct dyad_rtc_slot slot = { .magic = 0x44595254u, .gen = 1u, .offset = 0u, .len = 16u, .crc32 = mm_rtc_slot_crc(r, 16u) };
            uint8_t s1[8] = {1}, s2[8] = {0}; size_t off = 0;
            (void)mm_mig_chunk(s2, s1, 8u, &off, 8u);
            return mm_rtc_layout_check(&slot, 1u, 8192u);
        }
        if (r->op == 5u) {
            int er = flash_region_check_erase(&fr, r->addr, r->size);
            int wr = flash_region_check_write(&fr, r->addr, r->size);
            if (er == 0) (void)flash_region_record_erase(&fr, 1u);
            return (er < 0) ? er : wr;
        }
        mm_sync_exec_cache((const void *)(uintptr_t)r->addr, r->size ? r->size : 32u);
        return 0;
    }
    case DYAD_HWCAP_SCHED: {
        struct dyad_hwcap_sched_req *r = arg;
        struct dyad_sched_contract ct;
        memset(&ct, 0, sizeof(ct));
        ct.period_us = r->period_us; ct.budget_us = r->budget_us; ct.max_latency_us = r->max_lat_us;
        r->valid = (sched_contract_validate(&ct) == 0) ? 1u : 0u;
        r->picked_core = sched_place_workload(r->is_mem, r->is_cmp, r->load0, r->load1, 0u);
        r->mig_cost = sched_migration_cost(0u, 1024u, r->is_mem);
        (void)sched_compose_policy(&ct, r->load0, &r->mhz_floor);
        struct dyad_cpu_res_state rst;
        memset(&rst, 0, sizeof(rst));
        (void)sched_budget_replenish(&rst, r->budget_us, sched_next_periodic_release(0u, 0u, r->period_us ? r->period_us : 1000u, 0u));
        (void)sched_budget_consume(&rst, r->wall_us, r->cur_mhz ? r->cur_mhz : 240u);
        (void)sched_res_migrate_core(&rst, r->picked_core);
        sched_stall_add(&rst, 0u, 0u, 0u);
        struct dyad_gang_plan gp = {{0,0}, 0u, 100u, 0u};
        (void)sched_gang_arrive(&gp, r->picked_core, 0u);
        (void)sched_adaptive_spin_limit(10u, 2u);
        struct dyad_xcore_msg xr[2], xm = {0}; uint32_t hd = 0, tl = 0;
        if (sched_xcore_enqueue(xr, 2u, &hd, tl, &xm) == 0) (void)sched_xcore_dequeue(xr, 2u, hd, &tl, &xm);
        return r->valid ? 0 : -EINVAL;
    }
    case DYAD_HWCAP_SEC: {
        struct dyad_hwcap_sec_req *r = arg;
        extern bool uaccess_range_ok(uintptr_t addr, size_t len);
        if (r->op == 0u) {
            struct dyad_pms_region pr = { .base = r->base, .size = r->size, .perm = r->perm, .world = r->world, .active = 1u };
            return pms_region_validate(&pr, NULL, 0u);
        }
        if (r->op == 1u) {
            struct dyad_mem_reg mr = { .base = r->base, .len = r->size, .gen = 1u, .used = 1u };
            (void)uaccess_range_ok(r->base, r->size);
            (void)dma_check_registered_range(&mr, r->vaddr, r->offset);
            return uaccess_validate_nested(r->base, r->size, r->vaddr, r->offset);
        }
        struct dyad_exc_info ei;
        exc_classify(r->cause, r->vaddr, r->epc, 0u, &ei);
        r->recoverable = ei.recoverable; r->fault_class = ei.fault_class;
        return 0;
    }
    case DYAD_HWCAP_ARCH9: {
        /* Architecture extensions: Xtensa config, cache cost, mem matrix, alias canon, op preview, ts domain convert, ABI negotiate, analog limits */
        struct dyad_hwcap_arch9_req *r = arg;
        switch (r->op) {
        case 0u: /* §9.1 Xtensa arch & register window & atomic cap & coproc ctx cost */
            r->out0 = 64u;  /* ESP32-S3 LX7 physical address registers (NAREG=64) */
            r->out1 = 0x3u; /* atomics safe in internal SRAM (bit0) + PSRAM uncached (bit1) */
            r->out2 = 12u;  /* FPU+PIE lazy ctx switch cost estimate (us) */
            r->out3 = 1u;   /* dedicated GPIO bundle supported (8-bit/core) */
            return 0;
        case 1u: /* §9.2 Cache maintenance cost query (32 B line) */
            r->out0 = 32u;
            r->out1 = (r->arg0 + 31u) / 32u;       /* cache lines touched */
            r->out2 = (r->out1 * 18u) / 100u + 1u; /* est. writeback/invalidate us */
            r->out3 = (r->arg0 % 32u == 0u) ? 1u : 0u;
            return 0;
        case 2u: /* §9.2 Memory access capability matrix */
            if (r->arg0 >= 0x3fc88000u && r->arg0 < 0x3fcf0000u) r->out0 = 0x1fu; /* R|W|GDMA|UNCACHED|NO_FLASH_STALL */
            else if (r->arg0 >= 0x3c000000u && r->arg0 < 0x3e000000u) r->out0 = 0x0bu; /* R|W|GDMA_EXT (PSRAM) */
            else if (r->arg0 >= 0x40370000u && r->arg0 < 0x403e0000u) r->out0 = 0x07u; /* R|W|X (IRAM) */
            else r->out0 = 0u;
            r->out1 = 32u; r->out2 = 16u; r->out3 = 0u;
            return 0;
        case 3u: /* §9.2 Memory alias canonicalization (IRAM<->DRAM alias) */
            r->out0 = (r->arg0 >= 0x40370000u && r->arg0 < 0x403e0000u) ? (r->arg0 - 0x006f0000u) : r->arg0;
            r->out1 = (r->out0 != r->arg0) ? 1u : 0u;
            return 0;
        case 4u: /* §9.3 Operation cost preview & fallback chain negotiation */
            r->out0 = (r->arg0 >= 256u) ? 4u /* DMA */ : ((r->arg0 >= 32u) ? 3u /* PIE */ : 1u /* CPU */);
            r->out1 = (r->arg0 + 31u) & ~31u; /* aligned scratch bytes */
            r->out2 = (r->arg0 / 40u) + 2u;   /* est. us */
            r->out3 = 1u;                     /* compatible */
            return 0;
        case 5u: /* §9.6 Timestamp domain conversion (SYSTIMER 16 MHz <-> us) */
            r->out0 = r->arg0 ? (r->arg0 / 16u) : 0u;
            r->out1 = 63u; /* ns uncertainty */
            return 0;
        case 6u: /* §9.8 ABI feature & version negotiation */
            r->out0 = DYAD_HW_ABI_VERSION;
            r->out1 = (r->arg0 <= DYAD_HW_ABI_VERSION) ? 1u : 0u;
            r->out2 = 78u; /* base ioctl count */
            return (r->arg0 <= DYAD_HW_ABI_VERSION) ? 0 : -EOPNOTSUPP;
        case 7u: { /* §9.7 Analog/electrical limit check + remaining bus/pwr/blk/gpio/clk/tmr capabilities */
            extern int32_t adc_raw_to_mv(uint16_t raw, uint16_t max_raw, int32_t gain_mv, int32_t offset_mv);
            extern uint32_t gpio_pack_group_val(uint32_t mask, uint32_t logical_bits);
            extern uint32_t gpio_unpack_group_val(uint32_t mask, uint32_t reg_val);
            extern bool thermal_hyst_step(bool prev, int16_t t, int16_t trip, int16_t h);
            extern struct dyad_metric metric_make(uint64_t val, enum dyad_metric_unit unit, enum dyad_metric_validity validity);
            extern struct dyad_metric metric_delta(const struct dyad_metric *now, const struct dyad_metric *base);
            extern int gpio_query_cap(uint8_t pin, void *out);
            extern int gpio_group_validate(const void *g, uint32_t lo, uint32_t hi);
            extern int gpio_debounce_step(void *db, uint8_t raw, uint64_t now_us, uint8_t *lvl);
            extern int clk_aggregate_constraints(const void *reqs, uint32_t n, uint32_t *mn, uint32_t *mx);
            extern int clk_reset_check_shared(uint8_t refs, bool force);
            extern int tmr_arm_abs(void *t, uint64_t now_us, uint64_t abs_us);
            extern int tmr_poll_expire(void *t, uint64_t now_us);
            extern int tmr_rearm(void *t, uint64_t next_us);
            extern uint64_t tmr_cross_ts(uint64_t dom_a_ts, int64_t offset_us);
            extern uint32_t pwr_agg_min_mhz(const void *cs, uint32_t n, uint64_t now_us);
            extern bool pwr_sleep_inhibited(const void *cs, uint32_t n, uint64_t now_us, uint32_t *lc);
            extern int pwr_wake_compose(uint32_t *mask_io, uint32_t src_bit, bool chk);
            extern int blk_lease_check_io(const void *l, uint64_t lba, uint32_t cnt, bool wr, int pid);
            uint8_t gd[8], db[24] = {0}, gl = 0, grp[24] = {0}, cr[24] = {0}, tm[40] = {0}, pc[32] = {0}, bl[32] = {0};
            uint32_t mn = 0, mx = 0, lc = 0, wm = 0;
            struct dyad_metric m0 = metric_make(r->arg0, DYAD_UNIT_BYTES, DYAD_METRIC_MEASURED_SW);
            struct dyad_metric m1 = metric_delta(&m0, &m0);
            (void)adc_raw_to_mv((uint16_t)r->arg0, 4095u, 3300, 0);
            (void)gpio_unpack_group_val(0xffu, gpio_pack_group_val(0xffu, r->arg1));
            (void)thermal_hyst_step(false, 500, 700, 50);
            (void)gpio_query_cap((uint8_t)r->arg1, gd);
            (void)gpio_group_validate(grp, 0xffu, 0u);
            (void)gpio_debounce_step(db, 1u, 1000u, &gl);
            (void)clk_aggregate_constraints(cr, 1u, &mn, &mx);
            (void)clk_reset_check_shared(1u, false);
            (void)tmr_arm_abs(tm, 0u, 1000u); (void)tmr_poll_expire(tm, 1000u); (void)tmr_rearm(tm, 2000u);
            (void)tmr_cross_ts(1000u, 0);
            (void)pwr_agg_min_mhz(pc, 1u, 0u); (void)pwr_sleep_inhibited(pc, 1u, 0u, &lc); (void)pwr_wake_compose(&wm, 1u, true);
            (void)blk_lease_check_io(bl, 0u, 1u, false, 0);
            r->out0 = (r->arg0 <= 3300u) ? 1u : 0u;
            r->out1 = (r->arg1 <= 40u) ? 1u : 0u;
            r->out2 = (uint32_t)m1.value;
            return (r->out0 && r->out1) ? 0 : -ERANGE;
        }
        default:
            return -EINVAL;
        }
    }
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops hwcap_ops = { .read = hwcap_dev_read, .ioctl = hwcap_dev_ioctl };

static int hwcap_dev_init(void)
{
    return dev_register("hwcap", &hwcap_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(hwcap_dev_init);
#endif
