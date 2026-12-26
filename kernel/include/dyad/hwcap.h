/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Versioned ESP32-S3 hardware capability discovery, stable topology, memory capability
 * query, compute backend discovery, effective clock readback, subsystem cost estimates,
 * and metric unit/validity metadata. Placed in XIP flash (zero IRAM/BSS overhead). */
#ifndef DYAD_HWCAP_H
#define DYAD_HWCAP_H

#include <dyad/kernel.h>

#define DYAD_HW_ABI_VERSION     1u
#define DYAD_HW_FEAT_FPU_FP32   BIT(0)
#define DYAD_HW_FEAT_PIE_SIMD   BIT(1)
#define DYAD_HW_FEAT_GDMA       BIT(2)
#define DYAD_HW_FEAT_CRYPTO     BIT(3)
#define DYAD_HW_FEAT_USB_OTG    BIT(4)
#define DYAD_HW_FEAT_ULP        BIT(5)
#define DYAD_HW_FEAT_TWAI       BIT(6)
#define DYAD_HW_FEAT_SDMMC      BIT(7)
#define DYAD_HW_FEAT_LCD_CAM    BIT(8)
#define DYAD_HW_FEAT_SMP        BIT(9)

/* Peripheral topology capability flags */
#define HWCAP_DMA         BIT(0)
#define HWCAP_IRQ         BIT(1)
#define HWCAP_CLOCK_GATE  BIT(2)
#define HWCAP_RESET       BIT(3)
#define HWCAP_CRYPTO      BIT(4)
#define HWCAP_STREAM      BIT(5)
#define HWCAP_BUS         BIT(6)
#define HWCAP_TIMER       BIT(7)
#define HWCAP_ANALOG      BIT(8)
#define HWCAP_DISPLAY     BIT(9)
#define HWCAP_USB         BIT(10)
#define HWCAP_STORAGE     BIT(11)
#define HWCAP_ULP         BIT(12)

/* Stable ESP32-S3 hardware identifiers (independent of probe/registration order) */
enum dyad_hw_id {
    HWID_SPI2 = 0x0102u,
    HWID_SPI3 = 0x0103u,
    HWID_I2C0 = 0x0200u,
    HWID_I2C1 = 0x0201u,
    HWID_UART0 = 0x0300u,
    HWID_UART1 = 0x0301u,
    HWID_UART2 = 0x0302u,
    HWID_UHCI0 = 0x0310u,
    HWID_I2S0 = 0x0400u,
    HWID_I2S1 = 0x0401u,
    HWID_LCD_CAM = 0x0500u,
    HWID_ADC1 = 0x0601u,
    HWID_ADC2 = 0x0602u,
    HWID_MCPWM0 = 0x0700u,
    HWID_MCPWM1 = 0x0701u,
    HWID_LEDC = 0x0710u,
    HWID_PCNT = 0x0720u,
    HWID_RMT = 0x0730u,
    HWID_TWAI = 0x0800u,
    HWID_SDMMC = 0x0900u,
    HWID_USB_OTG = 0x0a00u,
    HWID_AES = 0x0b00u,
    HWID_SHA = 0x0b01u,
    HWID_RSA = 0x0b02u,
    HWID_HMAC = 0x0b03u,
    HWID_DS = 0x0b04u,
    HWID_RNG = 0x0b05u,
    HWID_ULP = 0x0c00u,
};

enum dyad_mem_zone_kind {
    DYAD_MEMZ_UNKNOWN = 0,
    DYAD_MEMZ_IRAM,
    DYAD_MEMZ_DRAM,
    DYAD_MEMZ_PSRAM,
    DYAD_MEMZ_RTC_SLOW,
    DYAD_MEMZ_IROM,
    DYAD_MEMZ_DROM,
    DYAD_MEMZ_ROM,
};

enum dyad_metric_unit {
    DYAD_UNIT_NONE = 0,
    DYAD_UNIT_CYCLES,
    DYAD_UNIT_US,
    DYAD_UNIT_BYTES,
    DYAD_UNIT_SAMPLES,
    DYAD_UNIT_FRAMES,
    DYAD_UNIT_UJ,
    DYAD_UNIT_MW,
    DYAD_UNIT_HZ,
};

enum dyad_metric_validity {
    DYAD_METRIC_MEASURED_HW = 0,
    DYAD_METRIC_MEASURED_SW = 1,
    DYAD_METRIC_ESTIMATED   = 2,
    DYAD_METRIC_MODEL       = 3,
};

struct dyad_metric {
    uint64_t value;
    uint8_t  unit;     /* enum dyad_metric_unit */
    uint8_t  validity; /* enum dyad_metric_validity */
    uint16_t reserved;
};

struct dyad_hw_desc {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t feature_flags;
    uint32_t errata_mask;
    uint8_t  chip_rev_major;
    uint8_t  chip_rev_minor;
    uint8_t  cpu_cores;
    uint8_t  cpu_online;
    uint16_t cpu_max_mhz;
    uint16_t cpu_cur_mhz;
    uint8_t  has_fpu_fp32;
    uint8_t  has_fpu_fp64;
    uint8_t  has_pie_simd;
    uint8_t  pie_align_bytes;
    uint8_t  cache_line_bytes;
    uint8_t  pms_regions;
    uint8_t  pms_granularity;
    uint8_t  gdma_tx_ch;
    uint8_t  gdma_rx_ch;
    uint8_t  psram_is_octal;
    uint16_t gdma_max_chunk;
    uint32_t sram_total;
    uint32_t sram_free;
    uint32_t sram_largest_free;
    uint32_t psram_total;
    uint32_t psram_free;
    uint32_t psram_largest_free;
    uint32_t flash_total;
    uint32_t rtc_slow_total;
    uint32_t user_pin_mask_lo; /* GPIO 0..31 usable on ESP32-S3FH4R2 */
    uint32_t user_pin_mask_hi; /* GPIO 32..48 usable on ESP32-S3FH4R2 */
    uint8_t  pin_count;
    uint8_t  spi_hosts;
    uint8_t  i2c_hosts;
    uint8_t  uarts;
    uint8_t  i2s_hosts;
    uint8_t  mcpwm_units;
    uint8_t  ledc_ch;
    uint8_t  pcnt_units;
    uint8_t  rmt_tx_ch;
    uint8_t  rmt_rx_ch;
    uint8_t  adc_units;
    uint8_t  touch_ch;
    uint8_t  clk_domains;
    uint8_t  reserved[3];
};

struct dyad_hw_topo_entry {
    uint16_t    hw_id;
    int8_t      gdma_trig;   /* 0..9 or -1 if no GDMA trigger */
    uint8_t     clk_domain;
    uint8_t     pwr_domain;
    uint8_t     irq_src;
    uint16_t    reserved;
    uint32_t    caps;        /* HWCAP_* */
    uint32_t    reg_base;
    uint32_t    reg_size;
    const char *name;
};

struct dyad_mem_cap {
    uint8_t  zone;               /* enum dyad_mem_zone_kind */
    uint8_t  dma_ok;
    uint8_t  cache_disabled_safe;
    uint8_t  executable;
    uint8_t  cacheable;
    uint8_t  retained_deep_sleep;
    uint8_t  align_req;
    uint8_t  cache_line_bytes;
};

struct dyad_hw_clocks {
    uint32_t cpu_mhz;
    uint32_t apb_hz;
    uint32_t rtc_slow_hz;
    uint32_t xtal_mhz;
};

struct dyad_compute_cap {
    uint8_t  cpu_online;
    uint8_t  has_fpu_fp32;
    uint8_t  has_fpu_fp64;
    uint8_t  has_pie_simd;
    uint8_t  pie_align_bytes;
    uint8_t  has_gdma_m2m;
    uint16_t reserved;
    uint32_t simd_vec_thresh_bytes;
    uint32_t dma_copy_thresh_bytes;
};

struct dyad_hw_cost {
    uint32_t sram_bytes;
    uint8_t  dma_tx_ch;
    uint8_t  dma_rx_ch;
    uint8_t  irq_lines;
    uint8_t  validity;      /* enum dyad_metric_validity (MODEL) */
    uint32_t est_active_mw;
};

int  hwcap_query(struct dyad_hw_desc *out, uint32_t req_abi, uint32_t out_size);
int  hwcap_topo_count(void);
int  hwcap_topo_get(int idx, struct dyad_hw_topo_entry *out);
int  hwcap_topo_find_id(uint16_t hw_id, struct dyad_hw_topo_entry *out);
int  hwcap_find_by_caps(uint32_t req_caps, int skip, struct dyad_hw_topo_entry *out);
int  hwcap_mem_query(const void *ptr, struct dyad_mem_cap *out);
int  hwcap_readback_clocks(struct dyad_hw_clocks *out);
int  hwcap_compute_query(struct dyad_compute_cap *out);
int  hwcap_cost_estimate(uint16_t hw_id, struct dyad_hw_cost *out);
int  hwcap_format(char *buf, size_t n);

#endif
