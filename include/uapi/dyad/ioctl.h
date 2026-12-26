/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dyad userspace ABI: device ioctl interface.
 *
 * Fixed 32-bit _IOC encoding gives a uniform flat ioctl ABI:
 *   bits 0..7 nr, 8..15 type, 16..29 size, 30..31 direction.
 * Rule: ioctl argument structs are FLAT (no pointers). Bulk data travels via
 * read()/write() on the same fd, never through pointers inside ioctl args.
 *
 * Device naming:
 *   /dev/<name>        local device
 */
#ifndef DYAD_UAPI_IOCTL_H
#define DYAD_UAPI_IOCTL_H

#include <stdint.h>

#define DYAD_IOC_NONE  0u
#define DYAD_IOC_WRITE 1u   /* user -> kernel */
#define DYAD_IOC_READ  2u   /* kernel -> user */

#define DYAD_IOC(dir, type, nr, size) \
    (((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) | ((uint32_t)(type) << 8) | (uint32_t)(nr))
#define DYAD_IO(t, n)        DYAD_IOC(DYAD_IOC_NONE, (t), (n), 0)
#define DYAD_IOR(t, n, T)    DYAD_IOC(DYAD_IOC_READ, (t), (n), sizeof(T))
#define DYAD_IOW(t, n, T)    DYAD_IOC(DYAD_IOC_WRITE, (t), (n), sizeof(T))
#define DYAD_IOWR(t, n, T)   DYAD_IOC(DYAD_IOC_READ | DYAD_IOC_WRITE, (t), (n), sizeof(T))
#define DYAD_IOC_DIR(c)      (((c) >> 30) & 3u)
#define DYAD_IOC_SIZE(c)     (((c) >> 16) & 0x3fffu)
#define DYAD_IOC_TYPE(c)     (((c) >> 8) & 0xffu)
#define DYAD_IOC_NR(c)       ((c) & 0xffu)

/* ================================================================ AES
 * /dev/aes : ioctl AES_SETUP, then write() plaintext/ciphertext and read()
 * the result (same length). GCM tag via AES_GET_TAG after final read.     */
struct dyad_aes_setup {
    uint8_t  mode;        /* DYAD_AES_ECB, CBC, CTR, CFB8, CFB128, OFB, GCM */
    uint8_t  dir;         /* 0 encrypt, 1 decrypt                         */
    uint8_t  key_len;     /* 16 or 32                                     */
    uint8_t  aad_len;     /* GCM additional data length (<= 64)           */
    uint8_t  key[32];
    uint8_t  iv[16];
    uint8_t  aad[64];
};
#define DYAD_AES_ECB 0
#define DYAD_AES_CBC 1
#define DYAD_AES_OFB 2
#define DYAD_AES_CTR 3
#define DYAD_AES_CFB8 4
#define DYAD_AES_CFB128 5
#define DYAD_AES_GCM 6
struct dyad_aes_tag { uint8_t tag[16]; };
#define DYAD_AES_SETUP     DYAD_IOW('A', 1, struct dyad_aes_setup)
#define DYAD_AES_GET_TAG   DYAD_IOR('A', 2, struct dyad_aes_tag)

/* ================================================================ SHA
 * /dev/sha : ioctl SHA_INIT(alg), write() data any number of times,
 * ioctl SHA_FINAL to get the digest.                                      */
#define DYAD_SHA1   0
#define DYAD_SHA224 1
#define DYAD_SHA256 2
#define DYAD_SHA384 3
#define DYAD_SHA512     4
#define DYAD_SHA512_224 5
#define DYAD_SHA512_256 6
struct dyad_sha_digest { uint8_t len; uint8_t _pad[3]; uint8_t digest[64]; };
#define DYAD_SHA_INIT      DYAD_IOW('S', 1, uint32_t)
#define DYAD_SHA_FINAL     DYAD_IOR('S', 2, struct dyad_sha_digest)

/* ================================================================ RSA / MPI
 * /dev/rsa : big-number accelerator. Operands are little-endian words.
 * Z = X^Y mod M (MODEXP), Z = X*Y mod M (MODMUL), Z = X*Y (MUL).
 * Because operands are large (up to 4096 bit = 512 bytes each) the request
 * is written with write(): struct dyad_mpi_req followed by X|Y|M words;
 * read() returns Z words.                                                  */
struct dyad_mpi_req { uint8_t op; uint8_t _pad; uint16_t words; /* 32-bit words per operand, <=128 */ };
#define DYAD_MPI_MODEXP 0
#define DYAD_MPI_MODMUL 1
#define DYAD_MPI_MUL    2

/* ================================================================ HMAC (eFuse key)
 * /dev/hmac : HMAC-SHA256 with a key that never leaves the eFuse block.    */
struct dyad_hmac_setup { uint8_t key_block; /* 0..5 = KEY0..KEY5 */ uint8_t _pad[3]; };
struct dyad_hmac_result { uint8_t mac[32]; };
#define DYAD_HMAC_SETUP    DYAD_IOW('H', 1, struct dyad_hmac_setup)
#define DYAD_HMAC_FINAL    DYAD_IOR('H', 2, struct dyad_hmac_result)

/* ================================================================ DS (digital signature)
 * /dev/ds : RSA private-key operation with eFuse-protected parameters.
 * write(): struct dyad_ds_req + encrypted params blob (ESP DS format);
 * read(): signature words.                                                  */
struct dyad_ds_req { uint8_t key_block; uint8_t _pad; uint16_t rsa_bits; uint8_t iv[16]; uint8_t msg[512]; };

/* ================================================================ RNG
 * /dev/random, /dev/urandom : read() returns hardware random bytes.        */
struct dyad_rng_stats { uint32_t bytes; uint32_t health_fail; uint8_t source; uint8_t _pad[3]; };
#define DYAD_RNG_STATS     DYAD_IOR('R', 1, struct dyad_rng_stats)

/* ================================================================ eFuse (read only by default)
 * /dev/efuse : read() gives the raw 4 KiB-ish readable area per block via
 * lseek(block*256). ioctls expose decoded fields.                           */
struct dyad_efuse_info {
    uint8_t  mac[6];
    uint8_t  chip_rev;
    uint8_t  secure_boot;      /* SECURE_BOOT_EN                               */
    uint8_t  flash_crypt_cnt;  /* odd = flash encryption on                   */
    uint8_t  key_purpose[6];
    uint8_t  dis_usb_jtag, dis_usb_serial_jtag, dis_usb_otg, dis_download_mode, secure_download;
    uint8_t  _pad[2];
    uint32_t wafer_version;
};
#define DYAD_EFUSE_INFO    DYAD_IOR('E', 1, struct dyad_efuse_info)

/* ================================================================ temperature
 * /dev/thermal : read() returns ascii, ioctl returns binary.               */
struct dyad_thermal { int16_t temp_c10; int16_t pred_c10; int16_t trip_c10[3]; int16_t hyst_c10; uint8_t throttle; uint8_t pressure_pct; };
#define DYAD_THERMAL_GET       DYAD_IOR('T', 1, struct dyad_thermal)
#define DYAD_THERMAL_SET_TRIPS DYAD_IOW('T', 2, struct dyad_thermal)

/* ================================================================ status LED (WS2812 on GPIO21)
 * /dev/led                                                                   */
struct dyad_led { uint8_t r, g, b; uint8_t mode; /* 0 solid, 1 blink, 2 breathe, 3 kernel status */ uint16_t period_ms; uint16_t flags; /* bit0: RGB order (0 = GRB) */ };
#define DYAD_LED_SET       DYAD_IOW('L', 1, struct dyad_led)
#define DYAD_LED_GET       DYAD_IOR('L', 2, struct dyad_led)

/* ================================================================ UIO: userspace drivers
 * /dev/uio/<periph>  e.g. /dev/uio/rmt, /dev/uio/i2s0, /dev/uio/wifi_mac
 * A process claims a peripheral; the kernel enables its clock, resets it,
 * routes its interrupt source(s) to a kernel stub which masks the source and
 * wakes the process (SYS_uio_wait). Registers are accessed via
 * UIO_REG_READ/UIO_REG_WRITE or mapped directly at `base`.                 */
struct dyad_uio_info { uint32_t base; uint32_t size; uint16_t irq_source[4]; uint8_t nirq; uint8_t node; uint16_t _pad; };
struct dyad_uio_reg  { uint32_t offset; uint32_t value; uint32_t mask; };
#define DYAD_UIO_CLAIM     DYAD_IOR('U', 1, struct dyad_uio_info)
#define DYAD_UIO_RELEASE   DYAD_IO('U', 2)
#define DYAD_UIO_IRQ_ENABLE DYAD_IOW('U', 3, uint32_t)   /* bitmask of irq index */
#define DYAD_UIO_REG_READ  DYAD_IOWR('U', 4, struct dyad_uio_reg)
#define DYAD_UIO_REG_WRITE DYAD_IOW('U', 5, struct dyad_uio_reg)
#define DYAD_UIO_RESET     DYAD_IO('U', 6)

/* ================================================================ ULP coprocessor
 * /dev/ulp : write() a ULP-RISC-V binary (loaded to RTC slow memory), then
 * ULP_START. read() at offset reads RTC slow memory (shared variables).     */
struct dyad_ulp_start { uint32_t entry; uint32_t wakeup_period_us; uint8_t type; /* 0 riscv, 1 fsm */ uint8_t _pad[3]; };
#define DYAD_ULP_START     DYAD_IOW('P', 1, struct dyad_ulp_start)
#define DYAD_ULP_STOP      DYAD_IO('P', 2)

/* ================================================================ log control */
struct dyad_log_ctl {
    int32_t  level;        /* -1=OFF, 0..8 */
    int32_t  mode;         /* 0=quiet .. 4=trace */
    uint32_t subsys_mask;  /* bit per subsystem */
};
#define DYAD_LOG_SET_CTL   DYAD_IOW('K', 1, struct dyad_log_ctl)
#define DYAD_LOG_GET_CTL   DYAD_IOR('K', 2, struct dyad_log_ctl)

/* ================================================================ radio backend
 * /dev/radio : kernel-managed RF power, clock, calibration, coex and raw
 * TX/RX frame queues. Higher-level userspace protocol stacks
 * handle association, authentication, encryption and protocols on top.    */
#define DYAD_RADIO_MODE_OFF      0
#define DYAD_RADIO_MODE_WIFI     1
#define DYAD_RADIO_MODE_BLE      2
#define DYAD_RADIO_MODE_COEX     3
#define DYAD_RADIO_MODE_LOOPBACK 4

struct dyad_radio_cfg {
    uint8_t  mode;          /* DYAD_RADIO_MODE_* */
    uint8_t  channel;       /* 1..14 for Wi-Fi, 0..39 for BLE */
    int8_t   tx_power_dbm;  /* -12..+20 dBm */
    uint8_t  coex_prio;     /* 0 balanced, 1 wifi, 2 ble */
};
struct dyad_radio_state {
    uint8_t  powered;
    uint8_t  mode;
    uint8_t  channel;
    int8_t   tx_power_dbm;
    uint8_t  calibrated;
    uint8_t  _pad[3];
    uint32_t tx_frames, rx_frames, rx_drops;
};
struct dyad_radio_cal { uint32_t len; };

#define DYAD_RADIO_POWER_ON  DYAD_IO('W', 1)
#define DYAD_RADIO_POWER_OFF DYAD_IO('W', 2)
#define DYAD_RADIO_CAL       DYAD_IOW('W', 3, struct dyad_radio_cal)
#define DYAD_RADIO_SET_CFG   DYAD_IOW('W', 4, struct dyad_radio_cfg)
#define DYAD_RADIO_GET_STATE DYAD_IOR('W', 5, struct dyad_radio_state)

/* ================================================================ USB modes
 * /dev/usb : kernel-managed USB controller mode and host connection state */
#define DYAD_USB_MODE_CDC    0
#define DYAD_USB_MODE_HID    1
#define DYAD_USB_MODE_MSC    2
#define DYAD_USB_MODE_VENDOR 3

struct dyad_usb_state {
    uint8_t mode;
    uint8_t host_connected;
    uint8_t suspended;
    uint8_t vbus_present;
    uint32_t rx_bytes, tx_bytes;
};
#define DYAD_USB_SET_MODE    DYAD_IOW('u', 1, uint32_t)
#define DYAD_USB_GET_STATE   DYAD_IOR('u', 2, struct dyad_usb_state)

/* ================================================================ BOOT button
 * /dev/button : on-board GPIO0 active-low button with debounce & press log */
struct dyad_btn_state {
    uint8_t  pressed;
    uint8_t  _pad[3];
    uint32_t press_count;
    uint32_t long_press_count;
    uint32_t last_duration_ms;
};
#define DYAD_BTN_GET_STATE   DYAD_IOR('B', 1, struct dyad_btn_state)

/* ================================================================ UART0
 * /dev/uart0 : independent per-board terminal/serial device (GPIO43/44)   */
struct dyad_uart_cfg {
    uint32_t baud;
    uint8_t  data_bits;     /* 5..8 */
    uint8_t  parity;        /* 0 none, 1 odd, 2 even */
    uint8_t  stop_bits;     /* 1 or 2 */
    uint8_t  raw;           /* 1 raw binary, 0 CRLF line discipline */
};
#define DYAD_UART_SET_CFG    DYAD_IOW('r', 1, struct dyad_uart_cfg)
#define DYAD_UART_GET_CFG    DYAD_IOR('r', 2, struct dyad_uart_cfg)
#define DYAD_UART_FLUSH      DYAD_IO('r', 3)

/* ================================================================ RTC & sleep
 * /dev/rtc : reset/wakeup cause, sleep timer, and persistent slow memory  */
struct dyad_rtc_info {
    uint32_t reset_reason;
    uint32_t wakeup_cause;
    uint64_t sleep_timer_us;
};
#define DYAD_RTC_GET_INFO    DYAD_IOR('C', 1, struct dyad_rtc_info)
#define DYAD_RTC_SLEEP_US    DYAD_IOW('C', 2, uint32_t)

/* ================================================================ hardware timer
 * /dev/timer : high-resolution SYSTIMER access                            */
struct dyad_timer_info {
    uint64_t now_us;
    uint32_t tick_hz;
    uint32_t _pad;
};
#define DYAD_TIMER_GET_INFO  DYAD_IOR('M', 1, struct dyad_timer_info)

/* ================================================================ terminal (console / host stdio)
 */
#define DYAD_TTY_SET_RAW   DYAD_IOW('t', 1, uint32_t)

/* ================================================================ radio capabilities */
struct dyad_radio_caps {
    uint8_t wifi_phy;      /* 802.11 b/g/n 1T1R */
    uint8_t ble_phy;       /* BLE 5.0 1M/2M/Coded */
    uint8_t coex;          /* shared 2.4 GHz coex arbiter */
    uint8_t tx_rx_ready;   /* 0 until calibrated RF/MAC stack loaded */
    uint16_t max_mhz_bw;   /* 40 MHz */
    uint16_t _pad;
};
#define DYAD_RADIO_GET_CAPS DYAD_IOR('W', 6, struct dyad_radio_caps)

struct dyad_radio_fw {
    uint32_t magic;         /* optional caller/vendor format tag */
    uint32_t flags;         /* bit0=wifi, bit1=ble */
    uint32_t size;          /* firmware image bytes (<= 262144) */
    uint32_t crc32;         /* caller CRC32 (0 = skip check) */
    uint64_t data_ptr;      /* user pointer to firmware bytes */
};
#define DYAD_RADIO_LOAD_FW   DYAD_IOW('W', 7, struct dyad_radio_fw)
#define DYAD_RADIO_UNLOAD_FW DYAD_IO('W', 8)

/* ================================================================ DSP / PIE / FPU */
struct dyad_dsp_info {
    uint8_t  has_pie;      /* 128-bit Q0-Q7 SIMD extensions */
    uint8_t  has_fpu;      /* single-precision FP32 FPU */
    uint8_t  vec_regs;     /* 8 */
    uint8_t  vec_bits;     /* 128 */
    uint32_t ccount;       /* CPU cycle counter snapshot */
    uint32_t selftest_ok;  /* bit0 PIE i16 add, bit1 PIE i16 dot, bit2 FP32 dot */
};
#define DYAD_DSP_GET_INFO  DYAD_IOR('D', 1, struct dyad_dsp_info)
#define DYAD_DSP_SELFTEST  DYAD_IOR('D', 2, struct dyad_dsp_info)

/* ================================================================ GPTimer (TG0/TG1) */
struct dyad_gptimer_cfg {
    uint32_t divider;      /* 2..65536 */
    uint8_t  count_up;     /* 1 up, 0 down */
    uint8_t  autoreload;   /* 1 reload on alarm */
    uint8_t  alarm_en;     /* 1 enable alarm */
    uint8_t  enable;       /* 1 run, 0 stop */
    uint64_t alarm_val;    /* 54-bit alarm threshold */
};
struct dyad_gptimer_val { uint64_t count; uint8_t alarm_fired; uint8_t _pad[7]; };
#define DYAD_GPT_SET_CFG   DYAD_IOW('G', 1, struct dyad_gptimer_cfg)
#define DYAD_GPT_GET_VAL   DYAD_IOR('G', 2, struct dyad_gptimer_val)
#define DYAD_GPT_LOAD      DYAD_IOW('G', 3, uint64_t)

/* ================================================================ Watchdogs */
struct dyad_wdt_info {
    uint8_t mwdt0_en, mwdt1_en, rwdt_en, swd_en;
    uint32_t feed_count;
};
#define DYAD_WDT_GET_INFO  DYAD_IOR('X', 1, struct dyad_wdt_info)
#define DYAD_WDT_FEED      DYAD_IO('X', 2)

/* ================================================================ ADC & Touch */
struct dyad_adc_req { uint8_t channel; uint8_t atten; uint16_t raw; uint32_t mv; };
#define DYAD_ADC_READ      DYAD_IOWR('a', 1, struct dyad_adc_req)
struct dyad_touch_req { uint8_t pad; uint8_t touched; uint16_t _pad; uint32_t value; uint32_t thresh; };
#define DYAD_TOUCH_READ    DYAD_IOWR('a', 2, struct dyad_touch_req)

/* ================================================================ PWM (LEDC / MCPWM / SigmaDelta) */
struct dyad_ledc_cfg { uint8_t ch; uint8_t timer; uint8_t pin; uint8_t bits; uint32_t freq_hz; uint32_t duty; };
#define DYAD_LEDC_SET      DYAD_IOW('p', 1, struct dyad_ledc_cfg)
struct dyad_sd_cfg { uint8_t ch; uint8_t pin; int8_t duty; uint8_t prescale; };
#define DYAD_SD_SET        DYAD_IOW('p', 2, struct dyad_sd_cfg)

/* ================================================================ PCNT */
struct dyad_pcnt_cfg { uint8_t unit; uint8_t pulse_pin; uint8_t ctrl_pin; uint8_t filter; int16_t low_lim; int16_t high_lim; };
struct dyad_pcnt_val { uint8_t unit; uint8_t _pad; int16_t count; };
#define DYAD_PCNT_CFG      DYAD_IOW('q', 1, struct dyad_pcnt_cfg)
#define DYAD_PCNT_READ     DYAD_IOWR('q', 2, struct dyad_pcnt_val)
#define DYAD_PCNT_CLEAR    DYAD_IOW('q', 3, uint32_t)

/* ================================================================ I2C */
struct dyad_i2c_cfg { uint8_t sda_pin; uint8_t scl_pin; uint16_t _pad; uint32_t freq_hz; };
#define DYAD_I2C_SET_CFG   DYAD_IOW('i', 1, struct dyad_i2c_cfg)

/* ================================================================ Generic peripheral caps */
struct dyad_periph_caps {
    char     name[16];
    uint32_t base;
    uint16_t irq_source;
    uint8_t  clock_ready;
    uint8_t  pin_attached;
};
#define DYAD_PERIPH_CAPS   DYAD_IOR('z', 1, struct dyad_periph_caps)

/* ================================================================ Debug (Assist Debug) */
struct dyad_dbg_info {
    uint8_t  sp_mon_enabled;
    uint8_t  sp_spilled;
    uint16_t _pad;
    uint32_t sp_min;
    uint32_t sp_max;
    uint32_t spill_pc;
};
#define DYAD_DBG_GET_INFO  DYAD_IOR('d', 1, struct dyad_dbg_info)

/* ================================================================ Cache maintenance */
struct dyad_cache_info {
    uint32_t icache_line;
    uint32_t dcache_line;
    uint32_t locked_bytes;
};
#define DYAD_CACHE_INFO    DYAD_IOR('c', 1, struct dyad_cache_info)

/* ================================================================ Extended DSP / Math */
struct dyad_dsp_bench {
    uint32_t ext_mask;     /* bit0 i8 dot, bit1 i16 sub/mul, bit2 i16 FIR, bit3 cplx16 mul, bit4 f32 add/mul, bit5 GEMM */
    uint32_t cycles_pie;
    uint32_t cycles_fpu;
    int32_t  sample_out;
};
#define DYAD_DSP_BENCH     DYAD_IOR('D', 3, struct dyad_dsp_bench)

/* ================================================================ Hardware Breakpoints / Watchpoints */
struct dyad_dbg_bp {
    uint8_t  slot;         /* 0 or 1 */
    uint8_t  enable;       /* 1 enable, 0 disable */
    uint8_t  kind;         /* 0 instr BP, 1 load WP, 2 store WP, 3 load+store WP */
    uint8_t  _pad;
    uint32_t addr;
};
#define DYAD_DBG_SET_BP    DYAD_IOW('d', 2, struct dyad_dbg_bp)
#define DYAD_DBG_SET_WP    DYAD_IOW('d', 3, struct dyad_dbg_bp)

/* ================================================================ GPIO Control (free pads only) */
struct dyad_gpio_cfg {
    uint8_t pin;
    uint8_t dir;           /* 0 input, 1 output */
    uint8_t pull;          /* 0 none, 1 pull-up, 2 pull-down */
    uint8_t flags;         /* bit0 open_drain, bit1 hold, bits 2..3 drive_strength (0..3) */
};
struct dyad_gpio_val { uint8_t pin; uint8_t level; uint16_t _pad; };
#define DYAD_GPIO_SET_CFG  DYAD_IOW('g', 1, struct dyad_gpio_cfg)
#define DYAD_GPIO_READ     DYAD_IOWR('g', 2, struct dyad_gpio_val)
#define DYAD_GPIO_WRITE    DYAD_IOW('g', 3, struct dyad_gpio_val)

/* ================================================================ UART mode (normal / RS485 / IrDA / loopback) */
#define DYAD_UART_MODE_NORMAL   0u
#define DYAD_UART_MODE_RS485    1u
#define DYAD_UART_MODE_IRDA     2u
#define DYAD_UART_MODE_LOOPBACK 3u
#define DYAD_UART_SET_MODE DYAD_IOW('r', 4, uint32_t)

/* ================================================================ I2C master transfer */
struct dyad_i2c_xfer {
    uint8_t addr;          /* 7-bit target address */
    uint8_t tx_len;        /* 0..32 */
    uint8_t rx_len;        /* 0..32 */
    uint8_t flags;         /* reserved */
    uint8_t tx[32];
    uint8_t rx[32];
};
#define DYAD_I2C_XFER      DYAD_IOWR('i', 2, struct dyad_i2c_xfer)

/* ================================================================ RMT (8 channels: 0..3 TX, 4..7 RX) */
struct dyad_rmt_cfg {
    uint8_t  ch;           /* 0..7 */
    uint8_t  pin;
    uint8_t  clk_div;      /* 1..255 */
    uint8_t  flags;        /* bit0 carrier_en, bit1 loop_en */
    uint16_t carrier_high;
    uint16_t carrier_low;
    uint16_t loop_count;
    uint16_t _pad;
};
struct dyad_rmt_syms {
    uint8_t  ch;
    uint8_t  count;        /* 1..16 */
    uint16_t _pad;
    uint32_t syms[16];     /* ESP32-S3 RMT item32 format */
};
#define DYAD_RMT_CFG       DYAD_IOW('R', 10, struct dyad_rmt_cfg)
#define DYAD_RMT_TX        DYAD_IOW('R', 11, struct dyad_rmt_syms)
#define DYAD_RMT_RX        DYAD_IOWR('R', 12, struct dyad_rmt_syms)

/* ================================================================ MCPWM */
struct dyad_mcpwm_cfg {
    uint8_t  timer;        /* 0..2 */
    uint8_t  op;           /* 0..2 */
    uint8_t  pin_a;        /* 0xff = unattached */
    uint8_t  pin_b;        /* 0xff = unattached */
    uint16_t period;       /* timer period ticks */
    uint16_t duty_a;       /* compare A ticks */
    uint16_t deadtime_red; /* rising edge dead-time */
    uint16_t deadtime_fed; /* falling edge dead-time */
    uint8_t  flags;        /* bit0 enable, bit1 fault_brake, bit2 capture_en */
    uint8_t  prescale;
    uint16_t _pad;
};
#define DYAD_MCPWM_CFG     DYAD_IOW('p', 3, struct dyad_mcpwm_cfg)

/* ================================================================ I2S / PDM / TDM Audio */
struct dyad_i2s_cfg {
    uint32_t sample_rate;  /* e.g. 16000, 44100, 48000 */
    uint8_t  bits;         /* 8, 16, 24, 32 */
    uint8_t  mode;         /* 0 std I2S, 1 TDM, 2 PDM */
    uint8_t  use_apll;
    uint8_t  bck_pin;      /* 0xff = unattached */
    uint8_t  ws_pin;       /* 0xff = unattached */
    uint8_t  data_pin;     /* 0xff = unattached */
    uint8_t  dir;          /* 0 TX, 1 RX */
    uint8_t  _pad;
};
#define DYAD_I2S_CFG       DYAD_IOW('s', 1, struct dyad_i2s_cfg)

/* ================================================================ TWAI (CAN 2.0) */
struct dyad_twai_cfg {
    uint32_t bitrate;      /* 25000..1000000 */
    uint8_t  mode;         /* 0 normal, 1 listen-only, 2 self-test */
    uint8_t  tx_pin;       /* 0xff = unattached */
    uint8_t  rx_pin;       /* 0xff = unattached */
    uint8_t  _pad;
};
struct dyad_twai_frame {
    uint32_t id;
    uint8_t  dlc;          /* 0..8 */
    uint8_t  flags;        /* bit0 ext_id, bit1 rtr, bit2 self_rx */
    uint8_t  _pad[2];
    uint8_t  data[8];
};
struct dyad_twai_status { uint8_t state, tx_err, rx_err, rx_cnt; uint32_t status_reg; };
#define DYAD_TWAI_CFG      DYAD_IOW('k', 1, struct dyad_twai_cfg)
#define DYAD_TWAI_TX       DYAD_IOW('k', 2, struct dyad_twai_frame)
#define DYAD_TWAI_RX       DYAD_IOR('k', 3, struct dyad_twai_frame)
#define DYAD_TWAI_STATUS   DYAD_IOR('k', 4, struct dyad_twai_status)

/* ================================================================ SDMMC Host */
struct dyad_sdmmc_cfg { uint8_t slot; uint8_t width; uint16_t clk_div; uint8_t dma_en; uint8_t _pad[3]; };
struct dyad_sdmmc_cmd { uint32_t cmd; uint32_t arg; uint32_t resp[4]; uint32_t rintsts; };
#define DYAD_SDMMC_CFG     DYAD_IOW('m', 1, struct dyad_sdmmc_cfg)
#define DYAD_SDMMC_CMD     DYAD_IOWR('m', 2, struct dyad_sdmmc_cmd)

/* ================================================================ LCD_CAM */
struct dyad_lcd_cam_cfg {
    uint8_t  mode;         /* 0 RGB, 1 I8080, 2 MOTO6800, 3 DVP_CAM */
    uint8_t  bus_width;    /* 8 or 16 */
    uint8_t  csc_mode;     /* 0 none, 1 RGB565->YUV422, 2 YUV422->RGB565, 3 YUV420, 4 YUV411 */
    uint8_t  clk_div;      /* >= 2 */
};
#define DYAD_LCD_CAM_CFG   DYAD_IOW('v', 1, struct dyad_lcd_cam_cfg)

/* ================================================================ RTC wakeup sources */
struct dyad_rtc_wakeup {
    uint32_t mask;         /* bit0 EXT0, bit1 EXT1, bit2 TIMER, bit3 TOUCH, bit4 ULP */
    uint32_t ext1_pins;    /* bitmask of RTC GPIOs */
    uint32_t timer_us;
};
#define DYAD_RTC_SET_WAKEUP DYAD_IOW('C', 3, struct dyad_rtc_wakeup)

/* ================================================================ General-purpose SPI2 / SPI3 */
struct dyad_spi_cfg {
    uint32_t freq_hz;
    uint8_t  mode;         /* 0..3 CPOL/CPHA */
    uint8_t  width;        /* 1, 2 (dual), 4 (quad) */
    uint8_t  cs_id;        /* 0..5 (SPI2) or 0..2 (SPI3) */
    uint8_t  use_dma;      /* 1 = use GDMA */
    uint8_t  sclk_pin, mosi_pin, miso_pin, cs_pin;
    uint8_t  wp_pin, hd_pin; /* for quad mode, 0xff = unused */
    uint8_t  cmd_bits, addr_bits;
    uint8_t  dummy_bits;
    uint8_t  _pad[3];
};
struct dyad_spi_xfer {
    uint16_t cmd;
    uint16_t len;          /* <= 256 */
    uint32_t addr;
    uint8_t  tx[256];
    uint8_t  rx[256];
};
#define DYAD_SPI_SET_CFG   DYAD_IOW('Q', 1, struct dyad_spi_cfg)
#define DYAD_SPI_XFER      DYAD_IOWR('Q', 2, struct dyad_spi_xfer)

/* ================================================================ UART extended */
struct dyad_uart_flow { uint8_t rts_pin, cts_pin, hw_rts, hw_cts; uint8_t rx_thresh; uint8_t _pad[3]; };
struct dyad_uart_pattern { uint8_t ch; uint8_t num; uint8_t enable; uint8_t _pad; uint32_t pre_idle, post_idle, gap_tout; };
#define DYAD_UART_SET_FLOW     DYAD_IOW('r', 5, struct dyad_uart_flow)
#define DYAD_UART_AUTOBAUD     DYAD_IOR('r', 6, uint32_t)
#define DYAD_UART_SET_PATTERN  DYAD_IOW('r', 7, struct dyad_uart_pattern)
#define DYAD_UART_SET_WAKEUP   DYAD_IOW('r', 8, uint32_t)
#define DYAD_UART_USE_DMA      DYAD_IOW('r', 9, uint32_t)

/* ================================================================ I2C extended & RTC I2C */
struct dyad_i2c_adv {
    uint8_t  mode;         /* 0 master, 1 slave */
    uint8_t  addr_10bit;
    uint8_t  glitch_filter;
    uint8_t  _pad;
    uint16_t slave_addr;
    uint16_t timeout_us;
};
struct dyad_rtc_i2c_xfer { uint8_t dev_addr, reg_addr, val, rw; /* rw: 0 read, 1 write */ };
#define DYAD_I2C_SET_ADV   DYAD_IOW('i', 3, struct dyad_i2c_adv)
#define DYAD_I2C_RECOVER   DYAD_IO('i', 4)
#define DYAD_RTC_I2C_XFER  DYAD_IOWR('i', 5, struct dyad_rtc_i2c_xfer)

/* ================================================================ I2S extended */
struct dyad_i2s_ext_cfg {
    uint32_t sample_rate;
    uint16_t tdm_slot_mask;
    uint8_t  bits;
    uint8_t  mode;         /* 0 std, 1 TDM, 2 PDM TX, 3 PDM RX */
    uint8_t  mclk_pin;     /* 0xff = unattached */
    uint8_t  bck_pin, ws_pin, tx_pin, rx_pin;
    uint8_t  full_duplex;
    uint8_t  use_dma;
    uint8_t  mclk_mult;    /* 128, 256, 384 */
};
struct dyad_i2s_stats { uint32_t tx_bytes, rx_bytes, underruns, overruns; uint32_t actual_hz; };
#define DYAD_I2S_EXT_CFG   DYAD_IOW('s', 2, struct dyad_i2s_ext_cfg)
#define DYAD_I2S_START     DYAD_IO('s', 3)
#define DYAD_I2S_STOP      DYAD_IO('s', 4)
#define DYAD_I2S_STATS     DYAD_IOR('s', 5, struct dyad_i2s_stats)

/* ================================================================ LCD_CAM extended */
struct dyad_lcd_timing {
    uint16_t h_res, v_res;
    uint16_t hsw, hbp, hfp;
    uint16_t vsw, vbp, vfp;
    uint8_t  hsync_pol, vsync_pol, de_pol, pclk_pol;
    uint8_t  pclk_pin, hsync_pin, vsync_pin, de_pin;
    uint8_t  data_pins[16];
};
struct dyad_lcd_fb_info { uint32_t width, height, bpp, stride, fb_bytes; uint8_t double_buf, active_buf, _pad[2]; };
#define DYAD_LCD_SET_TIMING DYAD_IOW('v', 2, struct dyad_lcd_timing)
#define DYAD_LCD_ALLOC_FB   DYAD_IOWR('v', 3, struct dyad_lcd_fb_info)
#define DYAD_LCD_SWAP_FB    DYAD_IO('v', 4)
#define DYAD_CAM_CAPTURE    DYAD_IOW('v', 5, uint32_t)

/* ================================================================ ADC continuous & Touch extended */
struct dyad_adc_cont_cfg {
    uint32_t sample_hz;
    uint8_t  num_patterns;  /* 1..8 */
    uint8_t  unit;          /* 1 or 2 */
    uint8_t  filter_en;
    uint8_t  filter_coeff;  /* 0..4 */
    uint8_t  channels[8];
    uint8_t  atten[8];
};
struct dyad_adc_thresh { uint8_t unit, idx, channel, enable; uint16_t low, high; };
struct dyad_touch_cfg {
    uint8_t  pad;           /* 1..14 */
    uint8_t  filter_mode;   /* 0..4 IIR */
    uint8_t  debounce;      /* 0..7 */
    uint8_t  waterproof_en;
    uint8_t  proximity_en;
    uint8_t  irq_en;
    uint16_t _pad;
    uint32_t thresh;
};
#define DYAD_ADC_CONT_START DYAD_IOW('a', 3, struct dyad_adc_cont_cfg)
#define DYAD_ADC_CONT_STOP  DYAD_IO('a', 4)
#define DYAD_ADC_SET_THRESH DYAD_IOW('a', 5, struct dyad_adc_thresh)
#define DYAD_TOUCH_SET_CFG  DYAD_IOW('a', 6, struct dyad_touch_cfg)
#define DYAD_TOUCH_BASE     DYAD_IOWR('a', 7, struct dyad_touch_req)

/* ================================================================ MCPWM / LEDC / Sigma-Delta extended */
struct dyad_mcpwm_ext {
    uint8_t  timer, op;
    uint8_t  gen_a_tez, gen_a_utea, gen_b_tez, gen_b_uteb;
    uint16_t duty_b;
    uint8_t  fault_pin;     /* 0xff = none */
    uint8_t  fault_mode;    /* 0 off, 1 cbc, 2 oneshot */
    uint8_t  sync_en, carrier_en;
    uint8_t  carrier_prescale, carrier_duty;
    uint8_t  cap_ch, cap_pin;
};
struct dyad_mcpwm_cap { uint8_t ch; uint8_t edge; uint16_t _pad; uint32_t timestamp; };
struct dyad_ledc_fade { uint8_t ch; uint8_t dir; uint16_t scale; uint16_t step_num; uint16_t cycle_num; uint16_t hpoint; uint8_t clk_src; uint8_t _pad; };
#define DYAD_MCPWM_EXT_CFG  DYAD_IOW('p', 4, struct dyad_mcpwm_ext)
#define DYAD_MCPWM_CAP_READ DYAD_IOWR('p', 5, struct dyad_mcpwm_cap)
#define DYAD_LEDC_FADE      DYAD_IOW('p', 6, struct dyad_ledc_fade)
#define DYAD_SD_RELEASE     DYAD_IOW('p', 7, uint32_t)

/* ================================================================ PCNT extended (ch1 + events + quad) */
struct dyad_pcnt_ext {
    uint8_t  unit, ch;      /* ch: 0 or 1 */
    uint8_t  pulse_pin, ctrl_pin;
    uint8_t  pos_mode, neg_mode;   /* 0 keep, 1 inc, 2 dec */
    uint8_t  lctrl_mode, hctrl_mode;
    int16_t  thres0, thres1;
    uint8_t  quad_mode;     /* 0 off, 1 x1, 2 x2, 4 x4 */
    uint8_t  _pad[3];
};
struct dyad_pcnt_val64 { uint8_t unit; uint8_t events; int16_t hw_count; int64_t total_count; };
#define DYAD_PCNT_EXT_CFG   DYAD_IOW('q', 4, struct dyad_pcnt_ext)
#define DYAD_PCNT_READ64    DYAD_IOWR('q', 5, struct dyad_pcnt_val64)

/* ================================================================ RMT extended */
struct dyad_rmt_ext_cfg {
    uint8_t  ch, mem_blocks, wrap_en, use_dma;
    uint8_t  rx_filter_ticks, sync_mask, carrier_demod, _pad;
    uint16_t rx_idle_thresh;
    uint16_t _pad2;
};
struct dyad_rmt_buf { uint8_t ch, _pad; uint16_t count; uint32_t syms[96]; };
#define DYAD_RMT_EXT_CFG    DYAD_IOW('R', 13, struct dyad_rmt_ext_cfg)
#define DYAD_RMT_TX_BIG     DYAD_IOW('R', 14, struct dyad_rmt_buf)
#define DYAD_RMT_RX_BIG     DYAD_IOWR('R', 15, struct dyad_rmt_buf)
#define DYAD_RMT_SYNC_TRIG  DYAD_IOW('R', 16, uint32_t)

/* ================================================================ SDMMC block & card stack */
struct dyad_sdmmc_blk { uint32_t lba, count; uint32_t data_len; };
struct dyad_sdmmc_info { uint32_t rca, capacity_blocks, block_size; uint8_t card_type, bus_width, inserted, _pad; };
#define DYAD_SDMMC_INIT     DYAD_IOR('m', 3, struct dyad_sdmmc_info)
#define DYAD_SDMMC_INFO     DYAD_IOR('m', 4, struct dyad_sdmmc_info)

/* ================================================================ TWAI filter & recovery */
struct dyad_twai_filter { uint32_t code, mask; uint8_t single_filter; uint8_t _pad[3]; };
#define DYAD_TWAI_FILTER    DYAD_IOW('k', 5, struct dyad_twai_filter)
#define DYAD_TWAI_RECOVER   DYAD_IO('k', 6)

/* ================================================================ USB Host / Role switch */
#define DYAD_USB_ROLE_DEVICE 0u
#define DYAD_USB_ROLE_HOST   1u
struct dyad_usb_host_dev { uint8_t addr, speed, dev_class, connected; uint16_t vid, pid; uint8_t num_eps, _pad[3]; };
#define DYAD_USB_SET_ROLE    DYAD_IOW('u', 3, uint32_t)
#define DYAD_USB_HOST_INFO   DYAD_IOR('u', 4, struct dyad_usb_host_dev)

/* ================================================================ ULP mailbox */
struct dyad_ulp_msg { uint32_t cmd, arg0, arg1, status; };
#define DYAD_ULP_MBOX_SEND   DYAD_IOW('P', 3, struct dyad_ulp_msg)
#define DYAD_ULP_MBOX_RECV   DYAD_IOR('P', 4, struct dyad_ulp_msg)

/* ================================================================ GPIO IRQ & RTC GPIO */
struct dyad_gpio_irq_cfg { uint8_t pin, trigger; /* 0 off, 1 rise, 2 fall, 3 any, 4 low, 5 high */ uint8_t sleep_hold, _pad; };
struct dyad_gpio_event { uint64_t ts_us; uint8_t pin, level, _pad[2]; };
#define DYAD_GPIO_SET_IRQ    DYAD_IOW('g', 4, struct dyad_gpio_irq_cfg)
#define DYAD_GPIO_RTC_HOLD   DYAD_IOW('g', 5, struct dyad_gpio_val)

/* ================================================================ Watchdog multi-stage */
struct dyad_wdt_cfg { uint8_t which; /* 0 mwdt0, 1 mwdt1, 2 rwdt */ uint8_t stages[4]; /* 0 off, 1 int, 2 cpu_rst, 3 sys_rst, 4 rtc_rst */ uint8_t _pad[3]; uint32_t timeout_ms; };
#define DYAD_WDT_SET_CFG     DYAD_IOW('X', 3, struct dyad_wdt_cfg)

/* ================================================================ GPTimer wait / clk */
#define DYAD_GPT_WAIT        DYAD_IOWR('G', 4, uint32_t)

/* ================================================================ Hardware Session Manager (/dev/hws) */
struct dyad_hws_req {
    uint32_t handle;       /* hws_handle_t (in/out) */
    uint16_t hw_id;        /* enum dyad_hw_id */
    uint16_t state;        /* enum dyad_hw_state */
    uint32_t flags;        /* HWS_F_EXCLUSIVE / HWS_F_SHARED / HWS_F_RESERVE_ONLY */
    uint32_t arg;          /* err_flags / quarantine on/off */
};
struct dyad_hws_cap {
    uint32_t free_slots;
    uint32_t total_slots;
};
#define DYAD_HWS_OPEN        DYAD_IOWR('h', 1, struct dyad_hws_req)
#define DYAD_HWS_CLOSE       DYAD_IOW('h', 2, struct dyad_hws_req)
#define DYAD_HWS_SET_STATE   DYAD_IOW('h', 3, struct dyad_hws_req)
#define DYAD_HWS_GET_STATE   DYAD_IOWR('h', 4, struct dyad_hws_req)
#define DYAD_HWS_FAULT       DYAD_IOW('h', 5, struct dyad_hws_req)
#define DYAD_HWS_RECOVER     DYAD_IOW('h', 6, struct dyad_hws_req)
#define DYAD_HWS_QUARANTINE  DYAD_IOW('h', 7, struct dyad_hws_req)
#define DYAD_HWS_CAPACITY    DYAD_IOR('h', 8, struct dyad_hws_cap)
struct dyad_hws_xfer { uint32_t handle; int32_t new_pid; };
struct dyad_hws_snap_req { uint32_t handle; uint16_t hw_id; uint16_t count; uint32_t gen; uint32_t words[8]; };
#define DYAD_HWS_TRANSFER    DYAD_IOW('h', 9, struct dyad_hws_xfer)
#define DYAD_HWS_SNAP_SAVE   DYAD_IOWR('h', 10, struct dyad_hws_snap_req)
#define DYAD_HWS_SNAP_REST   DYAD_IOWR('h', 11, struct dyad_hws_snap_req)

/* ================================================================ Hardware Capability Queries (/dev/hwcap) */
struct dyad_hwcap_topo_req {
    int32_t  idx;
    uint16_t hw_id;
    uint16_t irq_src;
    uint32_t caps;
    uint32_t reg_base;
    int16_t  clk_id;
    int16_t  dma_trig;
    char     name[16];
};
struct dyad_hwcap_cost_req {
    uint16_t hw_id;
    uint16_t _pad;
    uint32_t sram_bytes;
    uint32_t est_active_mw;
};
struct dyad_hwcap_mem_req {
    uint32_t zone_mask;
    uint32_t align_dma;
    uint32_t internal_free;
    uint32_t psram_free;
    uint32_t largest_free;
    uint8_t  octal_psram;
    uint8_t  cache_line;
    uint16_t _pad;
};
struct dyad_hwcap_compute_req {
    uint8_t  has_fpu_fp32;
    uint8_t  has_fpu_fp64;
    uint8_t  has_pie_simd;
    uint8_t  pie_align;
    uint32_t cpu_mhz;
    uint32_t cpu_cores;
};
#define DYAD_HWCAP_TOPO      DYAD_IOWR('w', 1, struct dyad_hwcap_topo_req)
#define DYAD_HWCAP_COST      DYAD_IOWR('w', 2, struct dyad_hwcap_cost_req)
#define DYAD_HWCAP_MEM       DYAD_IOR('w', 3, struct dyad_hwcap_mem_req)
#define DYAD_HWCAP_COMPUTE   DYAD_IOR('w', 4, struct dyad_hwcap_compute_req)

/* ================================================================ System Event Subscription (/dev/events) */
struct dyad_ev_sub_cfg {
    uint32_t src_mask;
    uint8_t  ovf_policy;    /* 0=drop_oldest, 1=drop_newest */
    uint8_t  counter_mode;  /* 1=count only, 0=ring records */
    uint16_t _pad;
    int32_t  sub_id;
};
struct dyad_ev_sub_rec {
    int32_t  sub_id;
    uint32_t seq;
    uint32_t src_id;
    uint32_t data;
    uint32_t dropped;
    uint64_t ts_us;
};
#define DYAD_EV_SUB_OPEN     DYAD_IOWR('V', 1, struct dyad_ev_sub_cfg)
#define DYAD_EV_SUB_READ     DYAD_IOWR('V', 2, struct dyad_ev_sub_rec)
#define DYAD_EV_SUB_COUNTER  DYAD_IOWR('V', 3, struct dyad_ev_sub_rec)
#define DYAD_EV_SUB_CLOSE    DYAD_IOW('V', 4, struct dyad_ev_sub_cfg)

/* ================================================================ Unified Async I/O (/dev/io_async) */
struct dyad_ioa_req {
    uint32_t op;
    uint32_t dev_id;
    uint32_t len;
    uint32_t flags;
    uint32_t dep_id;
    uint32_t timeout_us;
    uint32_t req_id;
    int32_t  status;
};
struct dyad_ioa_stats {
    uint32_t cq_drops;
    uint32_t hwev_overflow;
    int32_t  canceled;
    uint32_t _pad;
};
#define DYAD_IOA_SUBMIT      DYAD_IOWR('I', 1, struct dyad_ioa_req)
#define DYAD_IOA_POLL        DYAD_IOWR('I', 2, struct dyad_ioa_req)
#define DYAD_IOA_CANCEL_ALL  DYAD_IOR('I', 3, struct dyad_ioa_stats)
#define DYAD_IOA_STATS       DYAD_IOR('I', 4, struct dyad_ioa_stats)

/* ================================================================ Accelerator & SIMD Compute (/dev/accel) */
struct dyad_accel_stat_u {
    uint8_t  thermal_duty_pct;
    uint8_t  throttled;
    uint16_t _pad;
    uint32_t jobs_queued;
    uint32_t jobs_done;
};
struct dyad_accel_vec_i16 {
    uint32_t count;         /* <= 32 elements inline, pointer-free */
    uint8_t  mode;          /* 0=wrap, 1=sat */
    uint8_t  _pad[3];
    int16_t  a[32];
    int16_t  b[32];
    int16_t  out[32];
    int64_t  dot_result;
};
#define DYAD_ACCEL_STATS     DYAD_IOR('J', 1, struct dyad_accel_stat_u)
#define DYAD_ACCEL_VEC_ADD   DYAD_IOWR('J', 2, struct dyad_accel_vec_i16)
#define DYAD_ACCEL_VEC_DOT   DYAD_IOWR('J', 3, struct dyad_accel_vec_i16)
struct dyad_accel_gemm_i16 {
    uint32_t m, n, k;       /* <= 4x4 inline, pointer-free */
    int16_t  a[16];
    int16_t  b[16];
    int32_t  c[16];
};
#define DYAD_ACCEL_PAR_GEMM  DYAD_IOWR('J', 4, struct dyad_accel_gemm_i16)

/* ================================================================ Resource Broker (/dev/broker) */
struct dyad_rb_rt_req {
    int32_t  core;
    uint32_t period_us;
    uint32_t runtime_us;
    uint32_t irq_x1000;
    uint32_t mem_bw_x1000;
    uint32_t dma_kbps;
    uint32_t util_x1000;
    uint32_t bound_x1000;
    uint8_t  schedulable;
    uint8_t  _pad[3];
};
#define DYAD_RB_RT_ADMIT     DYAD_IOW('N', 1, struct dyad_rb_rt_req)
#define DYAD_RB_RT_ANALYZE   DYAD_IOWR('N', 2, struct dyad_rb_rt_req)
#define DYAD_RB_DMA_RESERVE  DYAD_IOW('N', 3, struct dyad_rb_rt_req)

/* ================================================================ Hardware Pipeline (/dev/pipe) */
struct dyad_pipe_req {
    uint32_t e2e_deadline_us;
    uint32_t stages;
    uint32_t cycles_ok;
    uint32_t cycles_fail;
    uint32_t last_dur_us;
    uint32_t missed_deadlines;
    int32_t  last_rc;
};
#define DYAD_PIPE_RUN        DYAD_IOWR('O', 1, struct dyad_pipe_req)
#define DYAD_PIPE_STATS      DYAD_IOR('O', 2, struct dyad_pipe_req)

/* ================================================================ GDMA Control (/dev/gdma) */
struct dyad_gdma_req {
    uint32_t bytes;
    uint32_t bw_kbps;
    uint32_t queue_wait_us;
    uint32_t deadline_us;
    uint32_t period_bytes;
    int32_t  req_id;
    uint8_t  ch;
    uint8_t  dir;           /* 0=RX, 1=TX */
    uint8_t  flag;          /* quarantine / pause / cyclic */
    uint8_t  ndesc;
    uint32_t residue;
    uint32_t descs_done;
};
#define DYAD_GDMA_ADMIT      DYAD_IOWR('y', 1, struct dyad_gdma_req)
#define DYAD_GDMA_CHAIN      DYAD_IOWR('y', 2, struct dyad_gdma_req)
#define DYAD_GDMA_PROGRESS   DYAD_IOWR('y', 3, struct dyad_gdma_req)
#define DYAD_GDMA_QUARANTINE DYAD_IOW('y', 4, struct dyad_gdma_req)
#define DYAD_GDMA_PAUSE      DYAD_IOW('y', 5, struct dyad_gdma_req)
#define DYAD_GDMA_HANDOFF    DYAD_IOW('y', 6, struct dyad_gdma_req)
#define DYAD_GDMA_PERIOD     DYAD_IOWR('y', 7, struct dyad_gdma_req)
#define DYAD_GDMA_ASYNC_BENCH DYAD_IOWR('y', 8, struct dyad_gdma_req)
#define DYAD_GDMA_CANCEL     DYAD_IOW('y', 9, struct dyad_gdma_req)
#define DYAD_GDMA_CFG_EXT    DYAD_IOWR('y', 10, struct dyad_gdma_req)

/* ================================================================ Extended /dev/hwcap (board, cfg, feat, mm, sched, pms, clk, flash, §9) */
struct dyad_hwcap_board_req {
    uint32_t abi_ver;
    uint32_t variant_id;
    uint32_t resv_pin_lo;
    uint32_t resv_pin_hi;
    uint32_t sdmmc_mask;
    uint8_t  usb_otg, usb_vbus, has_psram, pin_query;
    int32_t  pin_conflict;
};
struct dyad_hwcap_cfg_req {
    uint32_t hw_id;
    uint32_t driver_mask;
    uint32_t feature_mask;
    uint16_t max_procs, max_threads, max_fds, max_dma_reqs;
    uint32_t static_bss, code_xip, code_iram, worker_stack;
};
struct dyad_hwcap_feat_req {
    uint32_t ext_id;
    uint32_t abi_ver;
    uint32_t flags;
    uint32_t data_size;
    uint8_t  op;            /* 0=query, 1=register */
    uint8_t  _pad[3];
};
struct dyad_hwcap_perf_req {
    uint32_t event_id;
    uint32_t value;
    uint32_t overflows;
    uint32_t norm_cycles;
    uint32_t cpu_mhz;
    uint8_t  op;            /* 0=sample, 1=reserve, 2=release */
    uint8_t  _pad[3];
};
struct dyad_hwcap_mm_req {
    uint32_t size;
    uint32_t req_caps;
    uint32_t pref_zone;
    uint32_t align;
    uint32_t boundary;
    uint32_t alloc_len;
    uint32_t out_flags;
    uint32_t addr;
    uint8_t  op;            /* 0=negotiate, 1=crosses, 2=reg_add, 3=reg_revoke, 4=rtc_check, 5=flash_check, 6=sync_exec */
    uint8_t  crosses;
    uint16_t _pad;
    uint32_t gen;
};
struct dyad_hwcap_sched_req {
    uint32_t period_us;
    uint32_t budget_us;
    uint32_t max_lat_us;
    uint32_t wall_us;
    uint32_t cur_mhz;
    uint32_t mhz_floor;
    uint32_t mig_cost;
    uint8_t  load0, load1, is_mem, is_cmp;
    uint8_t  picked_core, valid, _pad[2];
};
struct dyad_hwcap_sec_req {
    uint32_t base;
    uint32_t size;
    uint32_t offset;
    uint32_t value;
    uint32_t cause;
    uint32_t vaddr;
    uint32_t epc;
    uint8_t  perm, world, recoverable, fault_class;
    uint8_t  op;            /* 0=pms_val, 1=uaccess_nested, 2=exc_classify, 3=reg_rule */
    uint8_t  _pad[3];
};
struct dyad_hwcap_arch9_req {
    uint32_t op;            /* 0=arch_info, 1=cache_cost, 2=mem_matrix, 3=mem_alias, 4=op_preview, 5=ts_conv, 6=abi_neg, 7=analog_lim */
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t out0;
    uint32_t out1;
    uint32_t out2;
    uint32_t out3;
};
#define DYAD_HWCAP_BOARD     DYAD_IOWR('w', 5, struct dyad_hwcap_board_req)
#define DYAD_HWCAP_CFG       DYAD_IOWR('w', 6, struct dyad_hwcap_cfg_req)
#define DYAD_HWCAP_FEAT      DYAD_IOWR('w', 7, struct dyad_hwcap_feat_req)
#define DYAD_HWCAP_PERF      DYAD_IOWR('w', 8, struct dyad_hwcap_perf_req)
#define DYAD_HWCAP_MM        DYAD_IOWR('w', 9, struct dyad_hwcap_mm_req)
#define DYAD_HWCAP_SCHED     DYAD_IOWR('w', 10, struct dyad_hwcap_sched_req)
#define DYAD_HWCAP_SEC       DYAD_IOWR('w', 11, struct dyad_hwcap_sec_req)
#define DYAD_HWCAP_ARCH9     DYAD_IOWR('w', 12, struct dyad_hwcap_arch9_req)

/* ================================================================ Extended /dev/hws */
struct dyad_hws_ext_req {
    uint32_t handle;
    uint32_t model;
    uint32_t target_cycles;
    uint32_t cycles_done;
    int32_t  last_rc;
    uint8_t  op;            /* 0=reclaim, 1=result, 2=is_quar, 3=tx_dry, 4=tx_commit, 5=revoke, 6=exec_step */
    uint8_t  state_out;
    uint16_t _pad;
};
#define DYAD_HWS_EXT         DYAD_IOWR('h', 12, struct dyad_hws_ext_req)

/* ================================================================ Extended /dev/pipe */
struct dyad_pipe_ext_req {
    uint32_t op;            /* 0=pause, 1=resume, 2=cancel, 3=crit_path, 4=jitter, 5=spsc_test, 6=fence_test, 7=own_check */
    uint32_t arg0;
    uint32_t arg1;
    uint32_t out0;
    uint32_t out1;
    uint32_t out2;
};
#define DYAD_PIPE_EXT        DYAD_IOWR('O', 3, struct dyad_pipe_ext_req)

/* ================================================================ Extended /dev/io_async */
struct dyad_ioa_ext_req {
    uint32_t op;            /* 0=ring_test, 1=group_cancel, 2=flush_seq, 3=evmux_test, 4=hwev_sub, 5=irq_diag */
    uint32_t arg0;
    uint32_t arg1;
    uint32_t out0;
    uint32_t out1;
    int32_t  rc;
};
#define DYAD_IOA_EXT         DYAD_IOWR('I', 5, struct dyad_ioa_ext_req)

/* ================================================================ Extended /dev/accel */
struct dyad_accel_ext_req {
    uint32_t op;            /* 0=select_be, 1=cal_update, 2=batch_val, 3=graph_cp, 4=par_gemm_f32, 5=par_audio_mix, 6=par_gray, 7=par_dag */
    uint32_t len;
    uint32_t flags;
    uint32_t out0;
    uint32_t out1;
    int32_t  rc;
};
#define DYAD_ACCEL_EXT       DYAD_IOWR('J', 5, struct dyad_accel_ext_req)

/* ================================================================ Extended /dev/broker */
struct dyad_rb_ext_req {
    uint32_t op;            /* 0=hw_acq, 1=hw_rel, 2=hw_rev, 3=tx_test, 4=dep_test, 5=energy_get, 6=lease_test, 7=predict, 8=fixed_prio, 9=coalesce */
    uint32_t res_id;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t out0;
    int32_t  rc;
};
#define DYAD_RB_EXT          DYAD_IOWR('N', 4, struct dyad_rb_ext_req)

/* ================================================================ /dev/hwobj (Unified HW Object, UDRV, Board, Exec Session) */
struct dyad_hwobj_req {
    uint32_t handle;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t out0;
    uint32_t out1;
};
#define DYAD_HWOBJ_REG         DYAD_IOWR('f', 1, struct dyad_hwobj_req)
#define DYAD_HWOBJ_OPEN        DYAD_IOW('f',  2, struct dyad_hwobj_req)
#define DYAD_HWOBJ_CLOSE       DYAD_IOW('f',  3, struct dyad_hwobj_req)
#define DYAD_HWOBJ_STATE       DYAD_IOW('f',  4, struct dyad_hwobj_req)
#define DYAD_HWOBJ_INFO        DYAD_IOWR('f', 5, struct dyad_hwobj_req)
#define DYAD_HWOBJ_ENUM        DYAD_IOWR('f', 6, struct dyad_hwobj_req)
#define DYAD_HWOBJ_REVOKE      DYAD_IOW('f',  7, struct dyad_hwobj_req)
#define DYAD_HWOBJ_TX          DYAD_IOWR('f', 8, struct dyad_hwobj_req)
#define DYAD_HWOBJ_RESULT_PUSH DYAD_IOW('f',  9, struct dyad_hwobj_req)
#define DYAD_HWOBJ_RESULT_POP  DYAD_IOR('f', 10, struct dyad_hwobj_req)
#define DYAD_HWOBJ_EV_POP      DYAD_IOR('f', 11, struct dyad_hwobj_req)
#define DYAD_HWOBJ_UDRV_OP     DYAD_IOWR('f', 12, struct dyad_hwobj_req)
#define DYAD_HWOBJ_BOARD_OP    DYAD_IOWR('f', 13, struct dyad_hwobj_req)
#define DYAD_HWOBJ_SESS_OP     DYAD_IOWR('f', 14, struct dyad_hwobj_req)

/* ================================================================ /dev/rtsync (Resource Broker §36, Hard RT §38, Sync/IPC §39) */
struct dyad_rts_req {
    uint32_t op;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t out0;
    uint32_t out1;
};
#define DYAD_RTS_RES_CAP       DYAD_IOWR('b', 1, struct dyad_rts_req)
#define DYAD_RTS_RES_ACQ       DYAD_IOWR('b', 2, struct dyad_rts_req)
#define DYAD_RTS_RES_REL       DYAD_IOWR('b', 3, struct dyad_rts_req)
#define DYAD_RTS_RT_OP         DYAD_IOWR('b', 4, struct dyad_rts_req)
#define DYAD_RTS_SYNC_OP       DYAD_IOWR('b', 5, struct dyad_rts_req)

/* ================================================================ /dev/hwbus (Async I/O §6, IRQ/Event §7, RT Pipeline §37, Crypto §28) */
struct dyad_hwb_req {
    uint32_t op;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t out0;
    uint32_t out1;
};
#define DYAD_HWB_AIO_OP        DYAD_IOWR('e', 1, struct dyad_hwb_req)
#define DYAD_HWB_IRQ_OP        DYAD_IOWR('e', 2, struct dyad_hwb_req)
#define DYAD_HWB_PIPE_OP       DYAD_IOWR('e', 3, struct dyad_hwb_req)
#define DYAD_HWB_CRYPTO_OP     DYAD_IOWR('e', 4, struct dyad_hwb_req)

/* ================================================================ /dev/hwsec (Key §28, RNG §29, Fault §32, Thermal §33, eFuse §34, Prot §35, Cfg §43, Perf §45) */
struct dyad_hwsec_req {
    uint32_t op;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t out0;
    uint32_t out1;
};
#define DYAD_HWSEC_KEY_OP        DYAD_IOWR('n', 1, struct dyad_hwsec_req)
#define DYAD_HWSEC_RNG_OP        DYAD_IOWR('n', 2, struct dyad_hwsec_req)
#define DYAD_HWSEC_FAULT_OP      DYAD_IOWR('n', 3, struct dyad_hwsec_req)
#define DYAD_HWSEC_PROT_OP       DYAD_IOWR('n', 4, struct dyad_hwsec_req)
#define DYAD_HWSEC_CFG_METRIC_OP DYAD_IOWR('n', 5, struct dyad_hwsec_req)

/* ================================================================ /dev/hwctl (CPU §2, Compute §3, Mem §4, GPIO §8, Clk/Pwr §9, Timer §10) */
struct dyad_hwc_req {
    uint32_t op;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t out0;
    uint32_t out1;
};
#define DYAD_HWC_CPU_OP        DYAD_IOWR('j', 1, struct dyad_hwc_req)
#define DYAD_HWC_COMPUTE_OP    DYAD_IOWR('j', 2, struct dyad_hwc_req)
#define DYAD_HWC_MEM_OP        DYAD_IOWR('j', 3, struct dyad_hwc_req)
#define DYAD_HWC_GPIO_OP       DYAD_IOWR('j', 4, struct dyad_hwc_req)
#define DYAD_HWC_CLK_PWR_OP    DYAD_IOWR('j', 5, struct dyad_hwc_req)
#define DYAD_HWC_TIMER_OP      DYAD_IOWR('j', 6, struct dyad_hwc_req)
#define DYAD_HWCX_SYS_OP       DYAD_IOWR('j', 7, struct dyad_hwc_req)
#define DYAD_HWCX_MEM_DMA_OP   DYAD_IOWR('j', 8, struct dyad_hwc_req)
#define DYAD_HWCX_GPIO_CLK_OP  DYAD_IOWR('j', 9, struct dyad_hwc_req)
#define DYAD_HWCX_RT_BOARD_OP  DYAD_IOWR('j', 10, struct dyad_hwc_req)
#define DYAD_HAB_OP_A          DYAD_IOWR('j', 11, struct dyad_hwc_req)
#define DYAD_HAB_OP_B          DYAD_IOWR('j', 12, struct dyad_hwc_req)

/* ================================================================ /dev/hwperiph (SPI §11, I2C §12, UART §13, ADC/Touch §14-15, PWM/SDM §16, PCNT/RMT §17, I2S §18) */
struct dyad_hwp_req {
    uint32_t op;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t out0;
    uint32_t out1;
};
#define DYAD_HWP_SPI_OP        DYAD_IOWR('l', 1, struct dyad_hwp_req)
#define DYAD_HWP_I2C_OP        DYAD_IOWR('l', 2, struct dyad_hwp_req)
#define DYAD_HWP_UART_OP       DYAD_IOWR('l', 3, struct dyad_hwp_req)
#define DYAD_HWP_ADC_TOUCH_OP  DYAD_IOWR('l', 4, struct dyad_hwp_req)
#define DYAD_HWP_PWM_PULSE_OP  DYAD_IOWR('l', 5, struct dyad_hwp_req)
#define DYAD_HWP_I2S_OP        DYAD_IOWR('l', 6, struct dyad_hwp_req)

/* ================================================================ /dev/hwmedia (§19 LCD/CAM, §20 CAN, §21 SDMMC/SDIO, §22-24 USB, §27 RF/BLE, §30 Flash/PSRAM, §31 Block) */
struct dyad_hwm_req {
    uint32_t op;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t out0;
    uint32_t out1;
};
#define DYAD_HWM_LCDCAM_OP     DYAD_IOWR('o', 1, struct dyad_hwm_req)
#define DYAD_HWM_CAN_SD_OP     DYAD_IOWR('o', 2, struct dyad_hwm_req)
#define DYAD_HWM_USB_OP        DYAD_IOWR('o', 3, struct dyad_hwm_req)
#define DYAD_HWM_RF_OP         DYAD_IOWR('o', 4, struct dyad_hwm_req)
#define DYAD_HWM_STORE_OP      DYAD_IOWR('o', 5, struct dyad_hwm_req)

/* ================================================================ /dev/hwpwr (§25 ULP, §26 PM/DFS/Sleep, §32 WDT, §33 Thermal, §34-35, §43-45) */
struct dyad_hpwr_req { uint32_t op, arg0, arg1, arg2, out0, out1; };
#define DYAD_HPWR_ULP_OP       DYAD_IOWR('F', 1, struct dyad_hpwr_req)
#define DYAD_HPWR_PM_OP        DYAD_IOWR('F', 2, struct dyad_hpwr_req)
#define DYAD_HPWR_WDT_THM_OP   DYAD_IOWR('F', 3, struct dyad_hpwr_req)
#define DYAD_HPWR_CFG_MOD_OP   DYAD_IOWR('F', 4, struct dyad_hpwr_req)

/* ================================================================ /dev/hwcrypto (§28 Crypto, §29 RNG, §30 Flash/PSRAM, §31 Block) */
struct dyad_hcr_req { uint32_t op, arg0, arg1, arg2, out0, out1; };
#define DYAD_HCR_CRYPTO_OP     DYAD_IOWR('Y', 1, struct dyad_hcr_req)
#define DYAD_HCR_RNG_OP        DYAD_IOWR('Y', 2, struct dyad_hcr_req)
#define DYAD_HCR_FLASH_OP      DYAD_IOWR('Y', 3, struct dyad_hcr_req)
#define DYAD_HCR_BLK_OP        DYAD_IOWR('Y', 4, struct dyad_hcr_req)

/* ================================================================ /dev/hwioext (§19 LCD/CAM, §20 CAN, §21 SDMMC, §22-24 USB, §27 RF/BLE) */
struct dyad_hio_req { uint32_t op, arg0, arg1, arg2, out0, out1; };
#define DYAD_HIO_LCDCAM_OP     DYAD_IOWR('Z', 1, struct dyad_hio_req)
#define DYAD_HIO_CAN_SD_OP     DYAD_IOWR('Z', 2, struct dyad_hio_req)
#define DYAD_HIO_USB_OP        DYAD_IOWR('Z', 3, struct dyad_hio_req)
#define DYAD_HIO_RF_OP         DYAD_IOWR('Z', 4, struct dyad_hio_req)

/* ================================================================ /dev/hwbusext (§11-§18 extended peripheral controls) */
struct dyad_hbx_req { uint32_t op, arg0, arg1, arg2, out0, out1; };
#define DYAD_HBX_BUS_OP        DYAD_IOWR('x', 1, struct dyad_hbx_req)
#define DYAD_HBX_UART_ADC_OP   DYAD_IOWR('x', 2, struct dyad_hbx_req)
#define DYAD_HBX_PWM_PULSE_OP  DYAD_IOWR('x', 3, struct dyad_hbx_req)
#define DYAD_HBX_AUDIO_OP      DYAD_IOWR('x', 4, struct dyad_hbx_req)

/* Compile-time ABI layout verification (§9.8) */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct dyad_hws_req) == 16u, "dyad_hws_req ABI size");
_Static_assert(sizeof(struct dyad_hwcap_topo_req) == 36u, "dyad_hwcap_topo_req ABI size");
_Static_assert(sizeof(struct dyad_ev_sub_cfg) == 12u, "dyad_ev_sub_cfg ABI size");
_Static_assert(sizeof(struct dyad_ioa_req) == 32u, "dyad_ioa_req ABI size");
_Static_assert(sizeof(struct dyad_rb_rt_req) == 36u, "dyad_rb_rt_req ABI size");
_Static_assert(sizeof(struct dyad_pipe_req) == 28u, "dyad_pipe_req ABI size");
_Static_assert(sizeof(struct dyad_gdma_req) == 36u, "dyad_gdma_req ABI size");
_Static_assert(sizeof(struct dyad_hwcap_arch9_req) == 32u, "dyad_hwcap_arch9_req ABI size");
_Static_assert(sizeof(struct dyad_hwobj_req) == 24u, "dyad_hwobj_req ABI size");
_Static_assert(sizeof(struct dyad_rts_req) == 24u, "dyad_rts_req ABI size");
_Static_assert(sizeof(struct dyad_hwb_req) == 24u, "dyad_hwb_req ABI size");
_Static_assert(sizeof(struct dyad_hwsec_req) == 24u, "dyad_hwsec_req ABI size");
_Static_assert(sizeof(struct dyad_hwc_req) == 24u, "dyad_hwc_req ABI size");
_Static_assert(sizeof(struct dyad_hwp_req) == 24u, "dyad_hwp_req ABI size");
_Static_assert(sizeof(struct dyad_hwm_req) == 24u, "dyad_hwm_req ABI size");
_Static_assert(sizeof(struct dyad_hpwr_req) == 24u, "dyad_hpwr_req ABI size");
_Static_assert(sizeof(struct dyad_hcr_req) == 24u, "dyad_hcr_req ABI size");
_Static_assert(sizeof(struct dyad_hio_req) == 24u, "dyad_hio_req ABI size");
_Static_assert(sizeof(struct dyad_hbx_req) == 24u, "dyad_hbx_req ABI size");
#endif

#endif
