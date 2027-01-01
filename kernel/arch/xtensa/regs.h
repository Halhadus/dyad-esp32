/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_REGS_H
#define DYAD_REGS_H

#include <stdint.h>

#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define REG_READ(addr)          REG32(addr)
#define REG_WRITE(addr, val)    (REG32(addr) = (uint32_t)(val))
#define REG_SET_BIT(addr, mask) (REG32(addr) |= (uint32_t)(mask))
#define REG_CLR_BIT(addr, mask) (REG32(addr) &= ~(uint32_t)(mask))
#define REG_SET_FIELD(addr, mask, shift, val) \
    (REG32(addr) = (REG32(addr) & ~(uint32_t)(mask)) | (((uint32_t)(val) << (shift)) & (uint32_t)(mask)))

#define S3_DMA_DRAM_LOW     0x3fc88000u
#define S3_DMA_DRAM_HIGH    0x3fcf0000u

#define DR_UART0_BASE       0x60000000u
#define DR_GPIO_BASE        0x60004000u
#define DR_EFUSE_BASE       0x60007000u
#define DR_RTCCNTL_BASE     0x60008000u
#define DR_SENS_BASE        0x60008800u
#define DR_IO_MUX_BASE      0x60009000u
#define DR_RMT_BASE         0x60016000u
#define DR_TG0_BASE         0x6001F000u
#define DR_TG1_BASE         0x60020000u
#define DR_RTC_SLOWMEM_BASE 0x60021000u
#define DR_SYSTIMER_BASE    0x60023000u
#define DR_SPI2_BASE        0x60024000u
#define DR_SPI3_BASE        0x60025000u
#define DR_SYSCON_BASE      0x60026000u
#define DR_USB_SJTAG_BASE   0x60038000u
#define DR_AES_BASE         0x6003A000u
#define DR_SHA_BASE         0x6003B000u
#define DR_RSA_BASE         0x6003C000u
#define DR_DS_BASE          0x6003D000u
#define DR_HMAC_BASE        0x6003E000u
#define DR_GDMA_BASE        0x6003F000u
#define DR_SYSTEM_BASE      0x600C0000u
#define DR_INT_BASE         0x600C2000u
#define DR_EXTMEM_BASE      0x600C4000u

/* SYSTEM */
#define SYSTEM_CORE_1_CONTROL_0_REG    (DR_SYSTEM_BASE + 0x0000u)
#define SYSTEM_CORE_1_CONTROL_1_REG    (DR_SYSTEM_BASE + 0x0004u)
#define SYSTEM_CPU_PER_CONF_REG        (DR_SYSTEM_BASE + 0x0010u)
#define SYSTEM_PERIP_CLK_EN0_REG       (DR_SYSTEM_BASE + 0x0018u)
#define SYSTEM_PERIP_CLK_EN1_REG       (DR_SYSTEM_BASE + 0x001cu)
#define SYSTEM_PERIP_RST_EN0_REG       (DR_SYSTEM_BASE + 0x0020u)
#define SYSTEM_PERIP_RST_EN1_REG       (DR_SYSTEM_BASE + 0x0024u)
#define SYSTEM_SYSCLK_CONF_REG         (DR_SYSTEM_BASE + 0x0060u)
#define SYSTEM_CPU_INTR_FROM_CPU_0_REG (DR_SYSTEM_BASE + 0x0030u)
#define SYSTEM_CPU_INTR_FROM_CPU_1_REG (DR_SYSTEM_BASE + 0x0034u)
#define SYSTEM_RSA_PD_CTRL_REG         (DR_SYSTEM_BASE + 0x0040u)
#define SYSTEM_RSA_MEM_PD              (1u << 0)
#define SYSTEM_RSA_MEM_FORCE_PU        (1u << 1)
#define SYSTEM_RSA_MEM_FORCE_PD        (1u << 2)

/* SYSTEM clock enable bits (bank 0: PERIP_CLK_EN0_REG) */
#define SYSTEM_CLK_EN_UART0      (1u << 2)
#define SYSTEM_CLK_EN_I2S0       (1u << 4)
#define SYSTEM_CLK_EN_UART1      (1u << 5)
#define SYSTEM_CLK_EN_SPI2       (1u << 6)
#define SYSTEM_CLK_EN_I2C0       (1u << 7)
#define SYSTEM_CLK_EN_RMT        (1u << 9)
#define SYSTEM_CLK_EN_PCNT       (1u << 10)
#define SYSTEM_CLK_EN_LEDC       (1u << 11)
#define SYSTEM_CLK_EN_TG0        (1u << 13)
#define SYSTEM_CLK_EN_TG1        (1u << 15)
#define SYSTEM_CLK_EN_SPI3       (1u << 16)
#define SYSTEM_CLK_EN_PWM0       (1u << 17)
#define SYSTEM_CLK_EN_I2C1       (1u << 18)
#define SYSTEM_CLK_EN_TWAI       (1u << 19)
#define SYSTEM_CLK_EN_PWM1       (1u << 20)
#define SYSTEM_CLK_EN_I2S1       (1u << 21)
#define SYSTEM_CLK_EN_SPI2_DMA   (1u << 22)
#define SYSTEM_CLK_EN_USB_OTG    (1u << 23)
#define SYSTEM_CLK_EN_SPI3_DMA   (1u << 27)
#define SYSTEM_CLK_EN_APB_SARADC (1u << 28)

/* SYSTEM clock enable bits (bank 1: PERIP_CLK_EN1_REG) */
#define SYSTEM_CLK_EN_PERI_BACKUP (1u << 0)
#define SYSTEM_CLK_EN_CRYPTO_AES  (1u << 1)
#define SYSTEM_CLK_EN_CRYPTO_SHA  (1u << 2)
#define SYSTEM_CLK_EN_CRYPTO_RSA  (1u << 3)
#define SYSTEM_CLK_EN_CRYPTO_DS   (1u << 4)
#define SYSTEM_CLK_EN_CRYPTO_HMAC (1u << 5)
#define SYSTEM_CLK_EN_DMA         (1u << 6)
#define SYSTEM_CLK_EN_SDIO_HOST   (1u << 7)
#define SYSTEM_CLK_EN_LCD_CAM     (1u << 8)
#define SYSTEM_CLK_EN_UART2       (1u << 9)
#define SYSTEM_CLK_EN_USB_DEVICE  (1u << 10)

/* SYSCON / WDEV */
#define SYSCON_WIFI_CLK_EN_REG   (DR_SYSCON_BASE + 0x0014u)
#define SYSCON_WIFI_RST_EN_REG   (DR_SYSCON_BASE + 0x0018u)
#define WDEV_RND_REG             0x6003507Cu

/* UART0/1/2 */
#define UART_FIFO_REG(b)         ((b) + 0x0000u)
#define UART_CLKDIV_REG(b)       ((b) + 0x0014u)
#define UART_STATUS_REG(b)       ((b) + 0x001cu)
#define UART_CONF0_REG(b)        ((b) + 0x0020u)
#define SYSTEM_CLK_EN_UART_MEM   (1u << 24)
#define UART_RS485_CONF_REG(b)   ((b) + 0x004cu)
#define UART_MEM_CONF_REG(b)     ((b) + 0x0060u)
#define UART_RX_FLOW_THRHD_SHIFT 7u
#define UART_RX_FLOW_THRHD_MASK  (0x3ffu << UART_RX_FLOW_THRHD_SHIFT)
#define UART_RX_FLOW_EN          BIT(22)
#define UART_TX_FLOW_EN          BIT(15)
#define UART_AUTOBAUD_EN         BIT(27)
#define UART_CLK_CONF_REG(b)     ((b) + 0x0078u)
#define UART_SCLK_DIV_SHIFT      12u
#define UART_SCLK_DIV_FIELDS     0x000fffffu
#define UART_ID_REG(b)           ((b) + 0x0080u)
#define UART_TXFIFO_CNT_MASK     (0x3ffu << 16)
#define UART_RXFIFO_CNT_MASK     (0x3ffu)

/* USB Serial/JTAG (CDC) */
#define USB_SJTAG_EP1_REG        (DR_USB_SJTAG_BASE + 0x0000u)
#define USB_SJTAG_EP1_CONF_REG   (DR_USB_SJTAG_BASE + 0x0004u)
#define USB_SJTAG_INT_RAW_REG    (DR_USB_SJTAG_BASE + 0x0008u)
#define USB_SJTAG_INT_ST_REG     (DR_USB_SJTAG_BASE + 0x000cu)
#define USB_SJTAG_INT_ENA_REG    (DR_USB_SJTAG_BASE + 0x0010u)
#define USB_SJTAG_INT_CLR_REG    (DR_USB_SJTAG_BASE + 0x0014u)
#define USB_SJTAG_FRAM_NUM_REG   (DR_USB_SJTAG_BASE + 0x0024u)
#define USB_SJTAG_RX_PKT_INT     BIT(2)
#define USB_SJTAG_WR_DONE        (1u << 0)
#define USB_SJTAG_TX_FREE        (1u << 1)
#define USB_SJTAG_RX_AVAIL       (1u << 2)

/* GPIO */
#define GPIO_OUT_REG             (DR_GPIO_BASE + 0x0004u)
#define GPIO_OUT_W1TS_REG        (DR_GPIO_BASE + 0x0008u)
#define GPIO_OUT_W1TC_REG        (DR_GPIO_BASE + 0x000cu)
#define GPIO_OUT1_W1TS_REG       (DR_GPIO_BASE + 0x0014u)
#define GPIO_OUT1_W1TC_REG       (DR_GPIO_BASE + 0x0018u)
#define GPIO_ENABLE_W1TS_REG     (DR_GPIO_BASE + 0x0024u)
#define GPIO_ENABLE_W1TC_REG     (DR_GPIO_BASE + 0x0028u)
#define GPIO_ENABLE1_W1TS_REG    (DR_GPIO_BASE + 0x0030u)
#define GPIO_ENABLE1_W1TC_REG    (DR_GPIO_BASE + 0x0034u)
#define GPIO_IN_REG              (DR_GPIO_BASE + 0x003cu)
#define GPIO_IN1_REG             (DR_GPIO_BASE + 0x0040u)
#define GPIO_STATUS_W1TC_REG     (DR_GPIO_BASE + 0x004cu)
#define GPIO_STATUS1_W1TC_REG    (DR_GPIO_BASE + 0x0058u)
#define GPIO_PIN_REG(n)          (DR_GPIO_BASE + 0x0074u + 4u * (n))
#define GPIO_FUNC_IN_SEL_REG(s)  (DR_GPIO_BASE + 0x0154u + 4u * (s))
#define GPIO_FUNC_OUT_SEL_REG(n) (DR_GPIO_BASE + 0x0554u + 4u * (n))

#define IO_MUX_GPIO_REG(n)       (DR_IO_MUX_BASE + 0x0004u + 4u * (n))
#define IO_MUX_FUN_IE            (1u << 9)
#define IO_MUX_FUN_WPU           (1u << 8)
#define IO_MUX_FUN_WPD           (1u << 7)
#define IO_MUX_MCU_SEL_SHIFT     12
#define IO_MUX_MCU_SEL_MASK      (7u << 12)
#define IO_MUX_DRV_SHIFT         10
#define IO_MUX_DRV_MASK          (3u << 10)

/* GPIO matrix signal indices (ESP32-S3) */
#define SIG_FSPICLK_IN   101
#define SIG_FSPICLK_OUT  101
#define SIG_FSPID_IN     103
#define SIG_FSPID_OUT    103
#define SIG_FSPIQ_IN     102
#define SIG_FSPIQ_OUT    102
#define SIG_FSPICS0_IN   110
#define SIG_FSPICS0_OUT  110
#define SIG_SPI3_CLK_IN  66
#define SIG_SPI3_CLK_OUT 66
#define SIG_SPI3_D_IN    68
#define SIG_SPI3_D_OUT   68
#define SIG_SPI3_Q_IN    67
#define SIG_SPI3_Q_OUT   67
#define SIG_SPI3_HD      69
#define SIG_SPI3_WP      70
#define SIG_SPI3_CS0_IN  71
#define SIG_SPI3_CS0_OUT 71
#define SIG_GPIO_OUT_IDX 256

/* SYSTIMER */
#define SYSTIMER_CONF_REG        (DR_SYSTIMER_BASE + 0x0000u)
#define SYSTIMER_UNIT0_OP_REG    (DR_SYSTIMER_BASE + 0x0004u)
#define SYSTIMER_UNIT0_VAL_HI    (DR_SYSTIMER_BASE + 0x0040u)
#define SYSTIMER_UNIT0_VAL_LO    (DR_SYSTIMER_BASE + 0x0044u)
#define SYSTIMER_TARGET0_HI      (DR_SYSTIMER_BASE + 0x001cu)
#define SYSTIMER_TARGET0_LO      (DR_SYSTIMER_BASE + 0x0020u)
#define SYSTIMER_TARGET0_CONF    (DR_SYSTIMER_BASE + 0x0034u)
#define SYSTIMER_COMP0_LOAD      (DR_SYSTIMER_BASE + 0x0050u)
#define SYSTIMER_INT_ENA_REG     (DR_SYSTIMER_BASE + 0x0064u)
#define SYSTIMER_INT_CLR_REG     (DR_SYSTIMER_BASE + 0x006cu)

/* Interrupt Matrix */
#define INT_CORE0_MAP(src)       (DR_INT_BASE + 0x0000u + 4u * (src))
#define INT_CORE1_MAP(src)       (DR_INT_BASE + 0x0800u + 4u * (src))

#define ETS_UHCI0_INTR_SOURCE    14
#define ETS_GPIO_INTR_SOURCE     16
#define ETS_SPI2_INTR_SOURCE     21
#define ETS_SPI3_INTR_SOURCE     22
#define ETS_LCD_CAM_INTR_SOURCE  24
#define ETS_I2S0_INTR_SOURCE     25
#define ETS_I2S1_INTR_SOURCE     26
#define ETS_UART0_INTR_SOURCE    27
#define ETS_UART1_INTR_SOURCE    28
#define ETS_UART2_INTR_SOURCE    29
#define ETS_SDIO_HOST_SOURCE     30
#define ETS_PWM0_INTR_SOURCE     31
#define ETS_PWM1_INTR_SOURCE     32
#define ETS_LEDC_INTR_SOURCE     35
#define ETS_TWAI_INTR_SOURCE     37
#define ETS_USB_INTR_SOURCE      38
#define ETS_RTC_CORE_SOURCE      39
#define ETS_RMT_INTR_SOURCE      40
#define ETS_PCNT_INTR_SOURCE     41
#define ETS_I2C_EXT0_SOURCE      42
#define ETS_I2C_EXT1_SOURCE      43
#define ETS_TG0_T0_SOURCE        50
#define ETS_TG0_T1_SOURCE        51
#define ETS_TG0_WDT_SOURCE       52
#define ETS_TG1_T0_SOURCE        53
#define ETS_TG1_T1_SOURCE        54
#define ETS_TG1_WDT_SOURCE       55
#define ETS_SYSTIMER_T0_SOURCE   57
#define ETS_SYSTIMER_T1_SOURCE   58
#define ETS_SYSTIMER_T2_SOURCE   59
#define ETS_APB_ADC_SOURCE       65
#define ETS_DMA_IN_CH0_SOURCE    66
#define ETS_DMA_OUT_CH0_SOURCE   71
#define ETS_RSA_INTR_SOURCE      76
#define ETS_AES_INTR_SOURCE      77
#define ETS_SHA_INTR_SOURCE      78
#define ETS_FROM_CPU_0_SOURCE    79
#define ETS_FROM_CPU_1_SOURCE    80
#define ETS_USB_SJTAG_SOURCE     96

/* RTC_CNTL / WDT */
#define RTC_CNTL_OPTIONS0_REG    (DR_RTCCNTL_BASE + 0x0000u)
#define RTC_CNTL_SLP_TIMER0_REG  (DR_RTCCNTL_BASE + 0x0004u)
#define RTC_CNTL_SLP_TIMER1_REG  (DR_RTCCNTL_BASE + 0x0008u)
#define RTC_CNTL_TIME_UPDATE_REG (DR_RTCCNTL_BASE + 0x000cu)
#define RTC_CNTL_TIME0_REG       (DR_RTCCNTL_BASE + 0x0010u)
#define RTC_CNTL_TIME1_REG       (DR_RTCCNTL_BASE + 0x0014u)
#define RTC_CNTL_STATE0_REG      (DR_RTCCNTL_BASE + 0x0018u)
#define RTC_CNTL_RESET_STATE_REG (DR_RTCCNTL_BASE + 0x0038u)
#define RTC_CNTL_WDTCONFIG0_REG  (DR_RTCCNTL_BASE + 0x0098u)
#define RTC_CNTL_WDTCONFIG1_REG  (DR_RTCCNTL_BASE + 0x009cu)
#define RTC_CNTL_WDTCONFIG2_REG  (DR_RTCCNTL_BASE + 0x00a0u)
#define RTC_CNTL_WDTCONFIG3_REG  (DR_RTCCNTL_BASE + 0x00a4u)
#define RTC_CNTL_WDTCONFIG4_REG  (DR_RTCCNTL_BASE + 0x00a8u)
#define RTC_CNTL_WDTFEED_REG     (DR_RTCCNTL_BASE + 0x00acu)
#define RTC_CNTL_WDTWPROTECT_REG (DR_RTCCNTL_BASE + 0x00b0u)
#define RTC_CNTL_SWD_CONF_REG    (DR_RTCCNTL_BASE + 0x00b4u)
#define RTC_CNTL_SWD_WPROTECT_REG (DR_RTCCNTL_BASE + 0x00b8u)
#define RTC_CNTL_WDT_WKEY        0x50d83aa1u
#define RTC_CNTL_SWD_WKEY        0x8f1d312au

/* TG WDT */
#define TG_WDTCONFIG0_REG(b)     ((b) + 0x0048u)
#define TG_WDTFEED_REG(b)        ((b) + 0x0060u)
#define TG_WDTWPROTECT_REG(b)    ((b) + 0x0064u)
#define TG_WDT_WKEY              0x50d83aa1u

/* Temperature sensor (SENS) */
#define SENS_SAR_TSENS_CTRL_REG  (DR_SENS_BASE + 0x0050u)
#define SENS_SAR_TSENS_CTRL2_REG (DR_SENS_BASE + 0x0054u)

/* SPI (GPSPI2 / GPSPI3) */
#define SPI_CMD_REG(b)           ((b) + 0x0000u)
#define SPI_ADDR_REG(b)          ((b) + 0x0004u)
#define SPI_CTRL_REG(b)          ((b) + 0x0008u)
#define SPI_CLOCK_REG(b)         ((b) + 0x000cu)
#define SPI_USER_REG(b)          ((b) + 0x0010u)
#define SPI_USER1_REG(b)         ((b) + 0x0014u)
#define SPI_MS_DLEN_REG(b)       ((b) + 0x001cu)
#define SPI_MISC_REG(b)          ((b) + 0x0020u)
#define SPI_DMA_CONF_REG(b)      ((b) + 0x0030u)
#define SPI_DMA_INT_ENA_REG(b)   ((b) + 0x0034u)
#define SPI_DMA_INT_CLR_REG(b)   ((b) + 0x0038u)
#define SPI_DMA_INT_RAW_REG(b)   ((b) + 0x003cu)
#define SPI_W0_REG(b)            ((b) + 0x0098u)
#define SPI_SLAVE_REG(b)         ((b) + 0x00e0u)
#define SPI_SLAVE1_REG(b)        ((b) + 0x00e4u)
#define SPI_CLK_GATE_REG(b)      ((b) + 0x00e8u)

#define SPI_TRANS_DONE           (1u << 12)
#define SPI_USR                  (1u << 24)
#define SPI_UPDATE               (1u << 23)
#define SPI_USER_DOUTDIN         (1u << 0)
#define SPI_USER_USR_MOSI        (1u << 27)
#define SPI_USER_USR_MISO        (1u << 28)
#define SPI_SLAVE_MODE           (1u << 26)
#define SPI_SLAVE_SOFT_RESET     (1u << 27)

/* Additional peripheral bases */
#define DR_GPIO_SD_BASE     0x60004f00u
#define DR_I2S0_BASE        0x6000F000u
#define DR_UART1_BASE       0x60010000u
#define DR_I2C0_BASE        0x60013000u
#define DR_PCNT_BASE        0x60017000u
#define DR_LEDC_BASE        0x60019000u
#define DR_MCPWM0_BASE      0x6001E000u
#define DR_I2C1_BASE        0x60027000u
#define DR_SDMMC_BASE       0x60028000u
#define DR_TWAI_BASE        0x6002B000u
#define DR_MCPWM1_BASE      0x6002C000u
#define DR_I2S1_BASE        0x6002D000u
#define DR_UART2_BASE       0x6002E000u
#define DR_APB_SARADC_BASE  0x60040000u
#define DR_LCD_CAM_BASE     0x60041000u
#define DR_ASSIST_DBG_BASE  0x600CE000u

/* Timer Groups (TG0/TG1, 4x 54-bit GP timers) */
#define TIMG_BASE(g)             ((g) ? DR_TG1_BASE : DR_TG0_BASE)
#define TIMG_T_CONFIG_REG(g,t)   (TIMG_BASE(g) + 0x0000u + 0x24u * (t))
#define TIMG_T_LO_REG(g,t)       (TIMG_BASE(g) + 0x0004u + 0x24u * (t))
#define TIMG_T_HI_REG(g,t)       (TIMG_BASE(g) + 0x0008u + 0x24u * (t))
#define TIMG_T_UPDATE_REG(g,t)   (TIMG_BASE(g) + 0x000cu + 0x24u * (t))
#define TIMG_T_ALARMLO_REG(g,t)  (TIMG_BASE(g) + 0x0010u + 0x24u * (t))
#define TIMG_T_ALARMHI_REG(g,t)  (TIMG_BASE(g) + 0x0014u + 0x24u * (t))
#define TIMG_T_LOADLO_REG(g,t)   (TIMG_BASE(g) + 0x0018u + 0x24u * (t))
#define TIMG_T_LOADHI_REG(g,t)   (TIMG_BASE(g) + 0x001cu + 0x24u * (t))
#define TIMG_T_LOAD_REG(g,t)     (TIMG_BASE(g) + 0x0020u + 0x24u * (t))
#define TIMG_INT_ENA_REG(g)      (TIMG_BASE(g) + 0x0070u)
#define TIMG_INT_RAW_REG(g)      (TIMG_BASE(g) + 0x0074u)
#define TIMG_INT_CLR_REG(g)      (TIMG_BASE(g) + 0x007cu)

/* LEDC (8ch, 4 timers) */
#define LEDC_CH_CONF0_REG(c)     (DR_LEDC_BASE + 0x0000u + 0x14u * (c))
#define LEDC_CH_HPOINT_REG(c)    (DR_LEDC_BASE + 0x0004u + 0x14u * (c))
#define LEDC_CH_DUTY_REG(c)      (DR_LEDC_BASE + 0x0008u + 0x14u * (c))
#define LEDC_CH_CONF1_REG(c)     (DR_LEDC_BASE + 0x000cu + 0x14u * (c))
#define LEDC_TIMER_CONF_REG(t)   (DR_LEDC_BASE + 0x00a0u + 0x08u * (t))
#define LEDC_TIMER_VAL_REG(t)    (DR_LEDC_BASE + 0x00a4u + 0x08u * (t))
#define LEDC_CONF_REG            (DR_LEDC_BASE + 0x00d0u)

/* PCNT (4 units, 8 channels) */
#define PCNT_U_CONF0_REG(u)      (DR_PCNT_BASE + 0x0000u + 0x0cu * (u))
#define PCNT_U_CONF1_REG(u)      (DR_PCNT_BASE + 0x0004u + 0x0cu * (u))
#define PCNT_U_CONF2_REG(u)      (DR_PCNT_BASE + 0x0008u + 0x0cu * (u))
#define PCNT_U_CNT_REG(u)        (DR_PCNT_BASE + 0x0030u + 0x04u * (u))
#define PCNT_INT_RAW_REG         (DR_PCNT_BASE + 0x0040u)
#define PCNT_INT_ENA_REG         (DR_PCNT_BASE + 0x0048u)
#define PCNT_INT_CLR_REG         (DR_PCNT_BASE + 0x004cu)
#define PCNT_CTRL_REG            (DR_PCNT_BASE + 0x0060u)

/* Sigma-Delta modulator (8ch) */
#define GPIO_SD_CH_REG(c)        (DR_GPIO_SD_BASE + 0x0000u + 0x04u * (c))
#define GPIO_SD_MISC_REG         (DR_GPIO_SD_BASE + 0x0024u)

/* I2C0/I2C1 */
#define I2C_BASE(i)              ((i) ? DR_I2C1_BASE : DR_I2C0_BASE)
#define I2C_SCL_LOW_REG(i)       (I2C_BASE(i) + 0x0000u)
#define I2C_CTR_REG(i)           (I2C_BASE(i) + 0x0004u)
#define I2C_SR_REG(i)            (I2C_BASE(i) + 0x0008u)
#define I2C_TO_REG(i)            (I2C_BASE(i) + 0x000cu)
#define I2C_FIFO_ST_REG(i)       (I2C_BASE(i) + 0x0014u)
#define I2C_FIFO_CONF_REG(i)     (I2C_BASE(i) + 0x0018u)
#define I2C_DATA_REG(i)          (I2C_BASE(i) + 0x001cu)
#define I2C_INT_RAW_REG(i)       (I2C_BASE(i) + 0x0020u)
#define I2C_INT_CLR_REG(i)       (I2C_BASE(i) + 0x0024u)
#define I2C_INT_ENA_REG(i)       (I2C_BASE(i) + 0x0028u)
#define I2C_SDA_HOLD_REG(i)      (I2C_BASE(i) + 0x0030u)
#define I2C_SDA_SAMPLE_REG(i)    (I2C_BASE(i) + 0x0034u)
#define I2C_SCL_HIGH_REG(i)      (I2C_BASE(i) + 0x0038u)
#define I2C_COMD_REG(i,k)        (I2C_BASE(i) + 0x0058u + 0x04u * (k))

/* Assist Debug (ESP32-S3 TRM: INT_ENA/RAW/RLS/CLR bits 8=SP_SPILL_MIN, 9=SP_SPILL_MAX) */
#define ASSIST_DBG_SP_SPILL_BITS    ((1u << 8) | (1u << 9))
#define ASSIST_DBG_CORE0_MONTR_ENA  (DR_ASSIST_DBG_BASE + 0x0000u)
#define ASSIST_DBG_CORE0_INTR_RAW   (DR_ASSIST_DBG_BASE + 0x0004u)
#define ASSIST_DBG_CORE0_INTR_RLS   (DR_ASSIST_DBG_BASE + 0x0008u)
#define ASSIST_DBG_CORE0_INTR_CLR   (DR_ASSIST_DBG_BASE + 0x000cu)
#define ASSIST_DBG_CORE0_SP_MIN     (DR_ASSIST_DBG_BASE + 0x003cu)
#define ASSIST_DBG_CORE0_SP_MAX     (DR_ASSIST_DBG_BASE + 0x0040u)
#define ASSIST_DBG_CORE0_SP_PC      (DR_ASSIST_DBG_BASE + 0x0044u)
#define ASSIST_DBG_CORE1_MONTR_ENA  (DR_ASSIST_DBG_BASE + 0x0090u)
#define ASSIST_DBG_CORE1_INTR_RAW   (DR_ASSIST_DBG_BASE + 0x0094u)
#define ASSIST_DBG_CORE1_INTR_RLS   (DR_ASSIST_DBG_BASE + 0x0098u)
#define ASSIST_DBG_CORE1_INTR_CLR   (DR_ASSIST_DBG_BASE + 0x009cu)
#define ASSIST_DBG_CORE1_SP_MIN     (DR_ASSIST_DBG_BASE + 0x00ccu)
#define ASSIST_DBG_CORE1_SP_MAX     (DR_ASSIST_DBG_BASE + 0x00d0u)
#define ASSIST_DBG_CORE1_SP_PC      (DR_ASSIST_DBG_BASE + 0x00d4u)

/* APB_SARADC / SENS */
#define APB_SARADC_CTRL_REG        (DR_APB_SARADC_BASE + 0x0000u)
#define APB_SARADC_CTRL2_REG       (DR_APB_SARADC_BASE + 0x0004u)
#define APB_SARADC_ARB_CTRL_REG    (DR_APB_SARADC_BASE + 0x0038u)
#define SENS_SAR_READER1_CTRL_REG  (DR_SENS_BASE + 0x0000u)
#define SENS_SAR_MEAS1_CTRL2_REG   (DR_SENS_BASE + 0x000cu)
#define SENS_SAR_MEAS1_MUX_REG     (DR_SENS_BASE + 0x0010u)
#define SENS_SAR_READER2_CTRL_REG  (DR_SENS_BASE + 0x0024u)
#define SENS_SAR_MEAS2_CTRL2_REG   (DR_SENS_BASE + 0x0030u)
#define SENS_SAR_POWER_XPD_REG     (DR_SENS_BASE + 0x003cu)
#define SENS_SAR_TOUCH_CONF_REG    (DR_SENS_BASE + 0x005cu)
#define SENS_SAR_TOUCH_DENOISE_REG (DR_SENS_BASE + 0x0060u)
#define SENS_SAR_TOUCH_THRES_REG(i) (DR_SENS_BASE + 0x0064u + 4u * (i))

/* RTC_CNTL sleep & ULP */
#define RTC_CNTL_WAKEUP_STATE_REG  (DR_RTCCNTL_BASE + 0x003cu)
#define RTC_CNTL_EXT_WAKEUP_CONF   (DR_RTCCNTL_BASE + 0x0064u)
#define RTC_CNTL_EXT_WAKEUP1_REG   (DR_RTCCNTL_BASE + 0x00e0u)
#define RTC_CNTL_ULP_CP_TIMER_REG  (DR_RTCCNTL_BASE + 0x00fcu)
#define RTC_CNTL_ULP_CP_CTRL_REG   (DR_RTCCNTL_BASE + 0x0100u)
#define RTC_CNTL_COCPU_CTRL_REG    (DR_RTCCNTL_BASE + 0x0104u)
#define RTC_CNTL_ULP_CP_TIMER1_REG (DR_RTCCNTL_BASE + 0x0134u)

/* AES (TRM-verified) */
#define AES_KEY_BASE             (DR_AES_BASE + 0x0000u)
#define AES_TEXT_IN_BASE         (DR_AES_BASE + 0x0020u)
#define AES_TEXT_OUT_BASE        (DR_AES_BASE + 0x0030u)
#define AES_MODE_REG             (DR_AES_BASE + 0x0040u)
#define AES_ENDIAN_REG           (DR_AES_BASE + 0x0044u)
#define AES_TRIGGER_REG          (DR_AES_BASE + 0x0048u)
#define AES_STATE_REG            (DR_AES_BASE + 0x004cu)
#define AES_IV_MEM               (DR_AES_BASE + 0x0050u)
#define AES_DMA_ENABLE_REG       (DR_AES_BASE + 0x0090u)
#define AES_BLOCK_MODE_REG       (DR_AES_BASE + 0x0094u)
#define AES_BLOCK_NUM_REG        (DR_AES_BASE + 0x0098u)
#define AES_INC_SEL_REG          (DR_AES_BASE + 0x009cu)
#define AES_AAD_BLOCK_NUM_REG    (DR_AES_BASE + 0x00a0u)
#define AES_BIT_VALID_NUM_REG    (DR_AES_BASE + 0x00a4u)
#define AES_CONTINUE_REG         (DR_AES_BASE + 0x00a8u)
#define AES_INT_CLEAR_REG        (DR_AES_BASE + 0x00acu)
#define AES_INT_ENA_REG          (DR_AES_BASE + 0x00b0u)
#define AES_DMA_EXIT_REG         (DR_AES_BASE + 0x00b8u)

/* SHA (TRM-verified) */
#define SHA_MODE_REG             (DR_SHA_BASE + 0x0000u)
#define SHA_T_STRING_REG         (DR_SHA_BASE + 0x0004u)
#define SHA_T_LENGTH_REG         (DR_SHA_BASE + 0x0008u)
#define SHA_BLOCK_NUM_REG        (DR_SHA_BASE + 0x000cu)
#define SHA_START_REG            (DR_SHA_BASE + 0x0010u)
#define SHA_CONTINUE_REG         (DR_SHA_BASE + 0x0014u)
#define SHA_BUSY_REG             (DR_SHA_BASE + 0x0018u)
#define SHA_DMA_START_REG        (DR_SHA_BASE + 0x001cu)
#define SHA_DMA_CONTINUE_REG     (DR_SHA_BASE + 0x0020u)
#define SHA_CLEAR_IRQ_REG        (DR_SHA_BASE + 0x0024u)
#define SHA_INT_ENA_REG          (DR_SHA_BASE + 0x0028u)
#define SHA_H_MEM                (DR_SHA_BASE + 0x0040u)
#define SHA_M_MEM                (DR_SHA_BASE + 0x0080u)

/* RSA (TRM-verified: fixes 0.11.0 offsets!) */
#define RSA_M_MEM                (DR_RSA_BASE + 0x0000u)
#define RSA_Z_MEM                (DR_RSA_BASE + 0x0200u)
#define RSA_Y_MEM                (DR_RSA_BASE + 0x0400u)
#define RSA_X_MEM                (DR_RSA_BASE + 0x0600u)
#define RSA_M_PRIME_REG          (DR_RSA_BASE + 0x0800u)
#define RSA_MODE_REG             (DR_RSA_BASE + 0x0804u)
#define RSA_QUERY_CLEAN_REG      (DR_RSA_BASE + 0x0808u)
#define RSA_MODEXP_START_REG     (DR_RSA_BASE + 0x080cu)
#define RSA_MOD_MULT_START_REG   (DR_RSA_BASE + 0x0810u)
#define RSA_MULT_START_REG       (DR_RSA_BASE + 0x0814u)
#define RSA_QUERY_IDLE_REG       (DR_RSA_BASE + 0x0818u)
#define RSA_CLEAR_INT_REG        (DR_RSA_BASE + 0x081cu)
#define RSA_CONSTANT_TIME_REG    (DR_RSA_BASE + 0x0820u)
#define RSA_SEARCH_OPEN_REG      (DR_RSA_BASE + 0x0824u)
#define RSA_SEARCH_POS_REG       (DR_RSA_BASE + 0x0828u)

/* eFuse */
#define EFUSE_RD_MAC_SPI_SYS_0   (DR_EFUSE_BASE + 0x0044u)
#define EFUSE_RD_MAC_SPI_SYS_1   (DR_EFUSE_BASE + 0x0048u)
#define EFUSE_RD_REPEAT_DATA0    (DR_EFUSE_BASE + 0x0030u)
#define EFUSE_RD_REPEAT_DATA1    (DR_EFUSE_BASE + 0x0034u)
#define EFUSE_RD_REPEAT_DATA2    (DR_EFUSE_BASE + 0x0038u)
#define EFUSE_RD_REPEAT_DATA3    (DR_EFUSE_BASE + 0x003cu)
#define EFUSE_RD_REPEAT_DATA4    (DR_EFUSE_BASE + 0x0040u)

/* GDMA (5 TX/RX channels) */
#define GDMA_IN_CONF0(ch)        (DR_GDMA_BASE + 0x0000u + 0xc0u * (ch))
#define GDMA_IN_CONF1(ch)        (DR_GDMA_BASE + 0x0004u + 0xc0u * (ch))
#define GDMA_IN_INT_RAW(ch)      (DR_GDMA_BASE + 0x0008u + 0xc0u * (ch))
#define GDMA_IN_INT_CLR(ch)      (DR_GDMA_BASE + 0x0014u + 0xc0u * (ch))
#define GDMA_IN_LINK(ch)         (DR_GDMA_BASE + 0x0020u + 0xc0u * (ch))
#define GDMA_IN_STATE(ch)        (DR_GDMA_BASE + 0x0024u + 0xc0u * (ch))
#define GDMA_IN_DSCR(ch)         (DR_GDMA_BASE + 0x0030u + 0xc0u * (ch))
#define GDMA_IN_PERI_SEL(ch)     (DR_GDMA_BASE + 0x0048u + 0xc0u * (ch))
#define GDMA_OUT_CONF0(ch)       (DR_GDMA_BASE + 0x0060u + 0xc0u * (ch))
#define GDMA_OUT_CONF1(ch)       (DR_GDMA_BASE + 0x0064u + 0xc0u * (ch))
#define GDMA_OUT_INT_RAW(ch)     (DR_GDMA_BASE + 0x0068u + 0xc0u * (ch))
#define GDMA_OUT_INT_CLR(ch)     (DR_GDMA_BASE + 0x0074u + 0xc0u * (ch))
#define GDMA_OUT_LINK(ch)        (DR_GDMA_BASE + 0x0080u + 0xc0u * (ch))
#define GDMA_OUT_STATE(ch)       (DR_GDMA_BASE + 0x0084u + 0xc0u * (ch))
#define GDMA_OUT_DSCR(ch)        (DR_GDMA_BASE + 0x0090u + 0xc0u * (ch))
#define GDMA_OUT_PERI_SEL(ch)    (DR_GDMA_BASE + 0x00a8u + 0xc0u * (ch))
#define GDMA_MISC_CONF_REG       (DR_GDMA_BASE + 0x03c8u)

/* GDMA peripheral select IDs (ESP32-S3 TRM) */
#define GDMA_PERI_MEM   0x3fu
#define GDMA_PERI_SPI2  0u
#define GDMA_PERI_SPI3  1u
#define GDMA_PERI_AES   6u
#define GDMA_PERI_SHA   7u
#define GDMA_PERI_ADC   8u
#define GDMA_PERI_RMT   9u

/* RMT (4 TX + 4 RX channels) */
#define RMT_CH0DATA_REG          (DR_RMT_BASE + 0x0000u)
#define RMT_CH_DATA_REG(c)       (DR_RMT_BASE + 0x0000u + 4u * (c))
#define RMT_CH0CONF0_REG         (DR_RMT_BASE + 0x0020u)
#define RMT_CH_TX_CONF0_REG(c)   (DR_RMT_BASE + 0x0020u + 4u * (c))
#define RMT_CH_RX_CONF0_REG(c)   (DR_RMT_BASE + 0x0030u + 8u * ((c) - 4u))
#define RMT_CH_RX_CONF1_REG(c)   (DR_RMT_BASE + 0x0034u + 8u * ((c) - 4u))
#define RMT_CH_STATUS_REG(c)     (DR_RMT_BASE + 0x0050u + 4u * (c))
#define RMT_INT_RAW_REG          (DR_RMT_BASE + 0x0070u)
#define RMT_INT_CLR_REG          (DR_RMT_BASE + 0x007cu)
#define RMT_CH_CARRIER_REG(c)    (DR_RMT_BASE + 0x0080u + 4u * (c))
#define RMT_CH_TX_LIM_REG(c)     (DR_RMT_BASE + 0x00a0u + 4u * (c))
#define RMT_CH_RX_LIM_REG(c)     (DR_RMT_BASE + 0x00b0u + 4u * ((c) - 4u))
#define RMT_SYS_CONF_REG         (DR_RMT_BASE + 0x00c0u)
#define RMT_MEM_BASE             (DR_RMT_BASE + 0x0800u)
#define SIG_RMT_OUT0             81
#define SIG_RMT_IN0              81

/* MCPWM0 / MCPWM1 */
#define MCPWM_BASE(i)              ((i) ? DR_MCPWM1_BASE : DR_MCPWM0_BASE)
#define MCPWM_CLK_CFG_REG(i)       (MCPWM_BASE(i) + 0x0000u)
#define MCPWM_TIMER_CFG0_REG(i,t)  (MCPWM_BASE(i) + 0x0004u + 0x10u * (t))
#define MCPWM_TIMER_CFG1_REG(i,t)  (MCPWM_BASE(i) + 0x0008u + 0x10u * (t))
#define MCPWM_GEN_TSTMP_A_REG(i,o) (MCPWM_BASE(i) + 0x0040u + 0x38u * (o))
#define MCPWM_DT_CFG_REG(i,o)      (MCPWM_BASE(i) + 0x0058u + 0x38u * (o))
#define MCPWM_DT_FED_CFG_REG(i,o)  (MCPWM_BASE(i) + 0x005cu + 0x38u * (o))
#define MCPWM_DT_RED_CFG_REG(i,o)  (MCPWM_BASE(i) + 0x0060u + 0x38u * (o))
#define MCPWM_FH_CFG0_REG(i,o)     (MCPWM_BASE(i) + 0x0068u + 0x38u * (o))
#define MCPWM_CAP_TIMER_CFG_REG(i) (MCPWM_BASE(i) + 0x00e8u)

/* I2S0 / I2S1 */
#define I2S_BASE(i)                ((i) ? DR_I2S1_BASE : DR_I2S0_BASE)
#define I2S_RX_CONF_REG(i)         (I2S_BASE(i) + 0x0020u)
#define I2S_TX_CONF_REG(i)         (I2S_BASE(i) + 0x0024u)
#define I2S_RX_CONF1_REG(i)        (I2S_BASE(i) + 0x0028u)
#define I2S_TX_CONF1_REG(i)        (I2S_BASE(i) + 0x002cu)
#define I2S_RX_CLKM_CONF_REG(i)    (I2S_BASE(i) + 0x0030u)
#define I2S_TX_CLKM_CONF_REG(i)    (I2S_BASE(i) + 0x0034u)
#define I2S_TX_PCM2PDM_CONF_REG(i) (I2S_BASE(i) + 0x0040u)
#define I2S_RX_TDM_CTRL_REG(i)     (I2S_BASE(i) + 0x0050u)
#define I2S_TX_TDM_CTRL_REG(i)     (I2S_BASE(i) + 0x0054u)

/* TWAI (CAN 2.0, SJA1000-compatible 32-bit spaced regs) */
#define TWAI_MODE_REG              (DR_TWAI_BASE + 0x0000u)
#define TWAI_CMD_REG               (DR_TWAI_BASE + 0x0004u)
#define TWAI_STATUS_REG            (DR_TWAI_BASE + 0x0008u)
#define TWAI_INT_REG               (DR_TWAI_BASE + 0x000cu)
#define TWAI_INT_ENA_REG           (DR_TWAI_BASE + 0x0010u)
#define TWAI_BUS_TIMING_0_REG      (DR_TWAI_BASE + 0x0018u)
#define TWAI_BUS_TIMING_1_REG      (DR_TWAI_BASE + 0x001cu)
#define TWAI_ERR_WARN_LIM_REG      (DR_TWAI_BASE + 0x0034u)
#define TWAI_RX_ERR_CNT_REG        (DR_TWAI_BASE + 0x0038u)
#define TWAI_TX_ERR_CNT_REG        (DR_TWAI_BASE + 0x003cu)
#define TWAI_DATA_REG(i)           (DR_TWAI_BASE + 0x0040u + 4u * (i))
#define TWAI_RX_MSG_CNT_REG        (DR_TWAI_BASE + 0x0074u)
#define TWAI_CLOCK_DIVIDER_REG     (DR_TWAI_BASE + 0x007cu)

/* SDMMC Host */
#define SDMMC_CTRL_REG             (DR_SDMMC_BASE + 0x0000u)
#define SDMMC_CLKDIV_REG           (DR_SDMMC_BASE + 0x0008u)
#define SDMMC_CLKENA_REG           (DR_SDMMC_BASE + 0x0010u)
#define SDMMC_CTYPE_REG            (DR_SDMMC_BASE + 0x0018u)
#define SDMMC_CMDARG_REG           (DR_SDMMC_BASE + 0x0028u)
#define SDMMC_CMD_REG              (DR_SDMMC_BASE + 0x002cu)
#define SDMMC_RESP0_REG            (DR_SDMMC_BASE + 0x0030u)
#define SDMMC_RINTSTS_REG          (DR_SDMMC_BASE + 0x0044u)
#define SDMMC_CDETECT_REG          (DR_SDMMC_BASE + 0x0050u)
#define SDMMC_BMOD_REG             (DR_SDMMC_BASE + 0x0080u)

/* LCD_CAM */
#define LCD_CAM_LCD_CLOCK_REG      (DR_LCD_CAM_BASE + 0x0000u)
#define LCD_CAM_CAM_CTRL_REG       (DR_LCD_CAM_BASE + 0x0004u)
#define LCD_CAM_CAM_RGB_YUV_REG    (DR_LCD_CAM_BASE + 0x000cu)
#define LCD_CAM_LCD_RGB_YUV_REG    (DR_LCD_CAM_BASE + 0x0010u)
#define LCD_CAM_LCD_USER_REG       (DR_LCD_CAM_BASE + 0x0014u)
#define LCD_CAM_LCD_MISC_REG       (DR_LCD_CAM_BASE + 0x0018u)
#define LCD_CAM_LCD_CTRL_REG       (DR_LCD_CAM_BASE + 0x001cu)

/* RTC wakeup cause & analog conf */
#define RTC_CNTL_ANA_CONF_REG      (DR_RTCCNTL_BASE + 0x0034u)
#define RTC_CNTL_DIG_PWC_REG       (DR_RTCCNTL_BASE + 0x0090u)
#define RTC_CNTL_DIG_ISO_REG       (DR_RTCCNTL_BASE + 0x0094u)
#define RTC_CNTL_SLP_WAKEUP_CAUSE  (DR_RTCCNTL_BASE + 0x0130u)

/* EXTMEM (cache/MMU) */
#define EXTMEM_DCACHE_CTRL_REG   (DR_EXTMEM_BASE + 0x0000u)
#define EXTMEM_DCACHE_CTRL1_REG  (DR_EXTMEM_BASE + 0x0004u)
#define EXTMEM_ICACHE_CTRL_REG   (DR_EXTMEM_BASE + 0x0060u)
#define EXTMEM_ICACHE_CTRL1_REG  (DR_EXTMEM_BASE + 0x0064u)

/* GDMA extended (interrupt enable, status, priority, SRAM FIFO size) */
#define GDMA_IN_INT_ST(ch)       (DR_GDMA_BASE + 0x000cu + 0xc0u * (ch))
#define GDMA_IN_INT_ENA(ch)      (DR_GDMA_BASE + 0x0010u + 0xc0u * (ch))
#define GDMA_IN_SUC_EOF_ADDR(ch) (DR_GDMA_BASE + 0x0028u + 0xc0u * (ch))
#define GDMA_IN_ERR_EOF_ADDR(ch) (DR_GDMA_BASE + 0x002cu + 0xc0u * (ch))
#define GDMA_IN_WEIGHT(ch)       (DR_GDMA_BASE + 0x003cu + 0xc0u * (ch))
#define GDMA_IN_PRI(ch)          (DR_GDMA_BASE + 0x0044u + 0xc0u * (ch))
#define GDMA_OUT_INT_ST(ch)      (DR_GDMA_BASE + 0x006cu + 0xc0u * (ch))
#define GDMA_OUT_INT_ENA(ch)     (DR_GDMA_BASE + 0x0070u + 0xc0u * (ch))
#define GDMA_OUT_EOF_ADDR(ch)    (DR_GDMA_BASE + 0x0088u + 0xc0u * (ch))
#define GDMA_OUT_WEIGHT(ch)      (DR_GDMA_BASE + 0x009cu + 0xc0u * (ch))
#define GDMA_OUT_PRI(ch)         (DR_GDMA_BASE + 0x00a4u + 0xc0u * (ch))
#define GDMA_IN_SRAM_SIZE(ch)    (DR_GDMA_BASE + 0x03ccu + 0x08u * (ch))
#define GDMA_OUT_SRAM_SIZE(ch)   (DR_GDMA_BASE + 0x03d0u + 0x08u * (ch))
#define GDMA_PERI_UHCI0          2u
#define GDMA_PERI_I2S0           3u
#define GDMA_PERI_I2S1           4u
#define GDMA_PERI_LCD_CAM        5u

/* UHCI0 (UART GDMA bridge) */
#define DR_UHCI0_BASE            0x60014000u
#define SYSTEM_CLK_EN_UHCI0      (1u << 8)
#define UHCI_CONF0_REG           (DR_UHCI0_BASE + 0x0000u)
#define UHCI_INT_RAW_REG         (DR_UHCI0_BASE + 0x0004u)
#define UHCI_INT_ST_REG          (DR_UHCI0_BASE + 0x0008u)
#define UHCI_INT_ENA_REG         (DR_UHCI0_BASE + 0x000cu)
#define UHCI_INT_CLR_REG         (DR_UHCI0_BASE + 0x0010u)
#define UHCI_APP_INT_SET_REG     (DR_UHCI0_BASE + 0x0014u)
#define UHCI_CONF1_REG           (DR_UHCI0_BASE + 0x0018u)
#define UHCI_ESCAPE_CONF_REG     (DR_UHCI0_BASE + 0x0024u)
#define UHCI_HUNG_CONF_REG       (DR_UHCI0_BASE + 0x0028u)
#define UHCI_PKT_THRES_REG       (DR_UHCI0_BASE + 0x0080u)

/* RTC_I2C (low-power RTC controller) */
#define DR_RTC_I2C_BASE          0x60008C00u
#define RTC_I2C_SCL_LOW_REG      (DR_RTC_I2C_BASE + 0x0000u)
#define RTC_I2C_CTRL_REG         (DR_RTC_I2C_BASE + 0x0004u)
#define RTC_I2C_STATUS_REG       (DR_RTC_I2C_BASE + 0x0008u)
#define RTC_I2C_TO_REG           (DR_RTC_I2C_BASE + 0x000cu)
#define RTC_I2C_SLAVE_ADDR_REG   (DR_RTC_I2C_BASE + 0x0010u)
#define RTC_I2C_SCL_HIGH_REG     (DR_RTC_I2C_BASE + 0x0014u)
#define RTC_I2C_SDA_DUTY_REG     (DR_RTC_I2C_BASE + 0x0018u)
#define RTC_I2C_SCL_START_REG    (DR_RTC_I2C_BASE + 0x001cu)
#define RTC_I2C_SCL_STOP_REG     (DR_RTC_I2C_BASE + 0x0020u)
#define RTC_I2C_INT_CLR_REG      (DR_RTC_I2C_BASE + 0x0024u)
#define RTC_I2C_INT_RAW_REG      (DR_RTC_I2C_BASE + 0x0028u)
#define RTC_I2C_INT_ST_REG       (DR_RTC_I2C_BASE + 0x002cu)
#define RTC_I2C_INT_ENA_REG      (DR_RTC_I2C_BASE + 0x0030u)
#define RTC_I2C_DATA_REG         (DR_RTC_I2C_BASE + 0x0034u)
#define RTC_I2C_CMD_REG(k)       (DR_RTC_I2C_BASE + 0x0038u + 4u * (k))

/* UART extended (IRQ, flow control, auto-baud, AT cmd pattern, wakeup) */
#define UART_INT_RAW_REG(b)      ((b) + 0x0004u)
#define UART_INT_ST_REG(b)       ((b) + 0x0008u)
#define UART_INT_ENA_REG(b)      ((b) + 0x000cu)
#define UART_INT_CLR_REG(b)      ((b) + 0x0010u)
#define UART_AUTOBAUD_REG(b)     ((b) + 0x0018u)
#define UART_CONF1_REG(b)        ((b) + 0x0024u)
#define UART_LOWPULSE_REG(b)     ((b) + 0x0028u)
#define UART_HIGHPULSE_REG(b)    ((b) + 0x002cu)
#define UART_RXD_CNT_REG(b)      ((b) + 0x0030u)
#define UART_FLOW_CONF_REG(b)    ((b) + 0x0034u)
#define UART_SLEEP_CONF_REG(b)   ((b) + 0x0038u)
#define UART_SWFC_CONF0_REG(b)   ((b) + 0x003cu)
#define UART_AT_CMD_PRECNT_REG(b) ((b) + 0x0050u)
#define UART_AT_CMD_POSTCNT_REG(b) ((b) + 0x0054u)
#define UART_AT_CMD_GAPTOUT_REG(b) ((b) + 0x0058u)
#define UART_AT_CMD_CHAR_REG(b)  ((b) + 0x005cu)

/* I2C extended (slave addr, filter, stop timing) */
#define I2C_SLAVE_ADDR_REG(i)    (I2C_BASE(i) + 0x0010u)
#define I2C_INT_ST_REG(i)        (I2C_BASE(i) + 0x002cu)
#define I2C_SCL_START_HOLD_REG(i) (I2C_BASE(i) + 0x0040u)
#define I2C_SCL_RSTART_SETUP_REG(i) (I2C_BASE(i) + 0x0044u)
#define I2C_SCL_STOP_HOLD_REG(i) (I2C_BASE(i) + 0x0048u)
#define I2C_SCL_STOP_SETUP_REG(i) (I2C_BASE(i) + 0x004cu)
#define I2C_FILTER_CFG_REG(i)    (I2C_BASE(i) + 0x0050u)
#define I2C_CLK_CONF_REG(i)      (I2C_BASE(i) + 0x0054u)

/* SYSTIMER TARGET1/2 */
#define SYSTIMER_TARGET_HI(c)    (DR_SYSTIMER_BASE + 0x001cu + 8u * (c))
#define SYSTIMER_TARGET_LO(c)    (DR_SYSTIMER_BASE + 0x0020u + 8u * (c))
#define SYSTIMER_TARGET_CONF(c)  (DR_SYSTIMER_BASE + 0x0034u + 4u * (c))
#define SYSTIMER_COMP_LOAD(c)    (DR_SYSTIMER_BASE + 0x0050u + 4u * (c))
#define SYSTIMER_INT_RAW_REG     (DR_SYSTIMER_BASE + 0x0068u)
#define SYSTIMER_INT_ST_REG      (DR_SYSTIMER_BASE + 0x0070u)

/* SDMMC extended (IDMAC & data path) */
#define SDMMC_PWREN_REG          (DR_SDMMC_BASE + 0x0004u)
#define SDMMC_CLKSRC_REG         (DR_SDMMC_BASE + 0x000cu)
#define SDMMC_TMOUT_REG          (DR_SDMMC_BASE + 0x0014u)
#define SDMMC_BLKSIZ_REG         (DR_SDMMC_BASE + 0x001cu)
#define SDMMC_BYTCNT_REG         (DR_SDMMC_BASE + 0x0020u)
#define SDMMC_INTMASK_REG        (DR_SDMMC_BASE + 0x0024u)
#define SDMMC_RESP1_REG          (DR_SDMMC_BASE + 0x0034u)
#define SDMMC_RESP2_REG          (DR_SDMMC_BASE + 0x0038u)
#define SDMMC_RESP3_REG          (DR_SDMMC_BASE + 0x003cu)
#define SDMMC_MINTSTS_REG        (DR_SDMMC_BASE + 0x0040u)
#define SDMMC_STATUS_REG         (DR_SDMMC_BASE + 0x0048u)
#define SDMMC_FIFOTH_REG         (DR_SDMMC_BASE + 0x004cu)
#define SDMMC_DBADDR_REG         (DR_SDMMC_BASE + 0x0088u)
#define SDMMC_IDSTS_REG          (DR_SDMMC_BASE + 0x008cu)
#define SDMMC_IDINTEN_REG        (DR_SDMMC_BASE + 0x0090u)
#define SDMMC_DATA_REG           (DR_SDMMC_BASE + 0x0200u)

/* APB_SARADC extended (pattern table, filter, threshold, DMA) */
#define APB_SARADC_FILTER_CTRL1_REG (DR_APB_SARADC_BASE + 0x0008u)
#define APB_SARADC_FSM_WAIT_REG     (DR_APB_SARADC_BASE + 0x000cu)
#define APB_SARADC_SAR1_PATT_TAB1   (DR_APB_SARADC_BASE + 0x0018u)
#define APB_SARADC_SAR2_PATT_TAB1   (DR_APB_SARADC_BASE + 0x0028u)
#define APB_SARADC_FILTER_CTRL0_REG (DR_APB_SARADC_BASE + 0x003cu)
#define APB_SARADC_THRES0_CTRL_REG  (DR_APB_SARADC_BASE + 0x0044u)
#define APB_SARADC_THRES1_CTRL_REG  (DR_APB_SARADC_BASE + 0x0048u)
#define APB_SARADC_INT_ENA_REG      (DR_APB_SARADC_BASE + 0x005cu)
#define APB_SARADC_INT_RAW_REG      (DR_APB_SARADC_BASE + 0x0060u)
#define APB_SARADC_INT_CLR_REG      (DR_APB_SARADC_BASE + 0x0068u)
#define APB_SARADC_DMA_CONF_REG     (DR_APB_SARADC_BASE + 0x006cu)
#define APB_SARADC_CLKM_CONF_REG    (DR_APB_SARADC_BASE + 0x0070u)

/* Touch extended */
#define SENS_SAR_TOUCH_SCAN_CTRL    (DR_SENS_BASE + 0x009cu)
#define SENS_SAR_TOUCH_STATUS(i)    (DR_SENS_BASE + 0x00a0u + 4u * (i))
#define RTC_CNTL_TOUCH_CTRL1_REG    (DR_RTCCNTL_BASE + 0x0108u)
#define RTC_CNTL_TOUCH_CTRL2_REG    (DR_RTCCNTL_BASE + 0x010cu)
#define RTC_CNTL_TOUCH_FILTER_CTRL  (DR_RTCCNTL_BASE + 0x011cu)
#define RTC_CNTL_TOUCH_APPROACH_REG (DR_RTCCNTL_BASE + 0x0118u)

/* I2S extended */
#define I2S_INT_RAW_REG(i)          (I2S_BASE(i) + 0x000cu)
#define I2S_INT_ST_REG(i)           (I2S_BASE(i) + 0x0010u)
#define I2S_INT_ENA_REG(i)          (I2S_BASE(i) + 0x0014u)
#define I2S_INT_CLR_REG(i)          (I2S_BASE(i) + 0x0018u)
#define I2S_RX_CLKM_DIV_CONF_REG(i) (I2S_BASE(i) + 0x0038u)
#define I2S_TX_CLKM_DIV_CONF_REG(i) (I2S_BASE(i) + 0x003cu)
#define I2S_RX_EOF_NUM_REG(i)       (I2S_BASE(i) + 0x0064u)
#define I2S_STATE_REG(i)            (I2S_BASE(i) + 0x006cu)

/* LCD_CAM extended */
#define LCD_CAM_CAM_CTRL1_REG       (DR_LCD_CAM_BASE + 0x0008u)
#define LCD_CAM_LCD_CTRL1_REG       (DR_LCD_CAM_BASE + 0x0020u)
#define LCD_CAM_LCD_CTRL2_REG       (DR_LCD_CAM_BASE + 0x0024u)
#define LCD_CAM_LC_DMA_INT_ENA_REG  (DR_LCD_CAM_BASE + 0x0064u)
#define LCD_CAM_LC_DMA_INT_RAW_REG  (DR_LCD_CAM_BASE + 0x0068u)
#define LCD_CAM_LC_DMA_INT_CLR_REG  (DR_LCD_CAM_BASE + 0x0070u)

/* MCPWM extended */
#define MCPWM_TIMER_SYNCI_CFG(i)    (MCPWM_BASE(i) + 0x0034u)
#define MCPWM_GEN_TSTMP_B_REG(i,o)  (MCPWM_BASE(i) + 0x0044u + 0x38u * (o))
#define MCPWM_GEN_A_REG(i,o)        (MCPWM_BASE(i) + 0x0050u + 0x38u * (o))
#define MCPWM_GEN_B_REG(i,o)        (MCPWM_BASE(i) + 0x0054u + 0x38u * (o))
#define MCPWM_CARRIER_CFG_REG(i,o)  (MCPWM_BASE(i) + 0x0064u + 0x38u * (o))
#define MCPWM_FH_CFG1_REG(i,o)      (MCPWM_BASE(i) + 0x006cu + 0x38u * (o))
#define MCPWM_FAULT_DETECT_REG(i)   (MCPWM_BASE(i) + 0x00e4u)
#define MCPWM_CAP_TIMER_PHASE(i)    (MCPWM_BASE(i) + 0x00ecu)
#define MCPWM_CAP_CH_CFG_REG(i,c)   (MCPWM_BASE(i) + 0x00f0u + 4u * (c))
#define MCPWM_CAP_CH_REG(i,c)       (MCPWM_BASE(i) + 0x00fcu + 4u * (c))
#define MCPWM_INT_ENA_REG(i)        (MCPWM_BASE(i) + 0x0110u)
#define MCPWM_INT_RAW_REG(i)        (MCPWM_BASE(i) + 0x0114u)
#define MCPWM_INT_CLR_REG(i)        (MCPWM_BASE(i) + 0x011cu)

/* LEDC interrupts */
#define LEDC_INT_RAW_REG            (DR_LEDC_BASE + 0x00c0u)
#define LEDC_INT_ENA_REG            (DR_LEDC_BASE + 0x00c8u)
#define LEDC_INT_CLR_REG            (DR_LEDC_BASE + 0x00ccu)

/* RMT extended */
#define RMT_INT_ENA_REG             (DR_RMT_BASE + 0x0078u)
#define RMT_TX_SIM_REG              (DR_RMT_BASE + 0x00c4u)
#define RMT_REF_CNT_RST_REG         (DR_RMT_BASE + 0x00c8u)
#define RMT_CH_RX_CARRIER_REG(c)    (DR_RMT_BASE + 0x0090u + 4u * ((c) - 4u))

/* TWAI acceptance filter */
#define TWAI_ACR0_REG               (DR_TWAI_BASE + 0x0040u)
#define TWAI_AMR0_REG               (DR_TWAI_BASE + 0x0050u)

/* RTC sleep/retention/clock */
#define RTC_CNTL_CLK_CONF_REG       (DR_RTCCNTL_BASE + 0x0074u)
#define RTC_CNTL_SLOW_CLK_CONF_REG  (DR_RTCCNTL_BASE + 0x0078u)
#define RTC_CNTL_PWC_REG            (DR_RTCCNTL_BASE + 0x0088u)
#define RTC_CNTL_STORE0_REG         (DR_RTCCNTL_BASE + 0x0050u)
#define RTC_CNTL_STORE1_REG         (DR_RTCCNTL_BASE + 0x0054u)
#define RTC_CNTL_STORE2_REG         (DR_RTCCNTL_BASE + 0x0058u)
#define RTC_CNTL_STORE3_REG         (DR_RTCCNTL_BASE + 0x005cu)
#define RTC_CNTL_XTAL32K_CLK_FACTOR (DR_RTCCNTL_BASE + 0x00f4u)
#define RTC_CNTL_XTAL32K_CONF_REG   (DR_RTCCNTL_BASE + 0x00f8u)
#define RTC_CNTL_GLITCH_SEL_REG     (DR_RTCCNTL_BASE + 0x0144u)
#define RTC_CNTL_DIG_ISO_REG_SAVE   RTC_CNTL_DIG_ISO_REG

/* SPI dual/quad/multi-CS */
#define SPI_USER2_REG(b)            ((b) + 0x0018u)
#define SPI_DMA_INT_ST_REG(b)       ((b) + 0x0040u)

/* GPIO interrupt status */
#define GPIO_STATUS_REG             (DR_GPIO_BASE + 0x0044u)
#define GPIO_STATUS1_REG            (DR_GPIO_BASE + 0x0050u)

/* Extra GPIO matrix signals */
#define SIG_FSPICS1_OUT             111
#define SIG_FSPICS2_OUT             112
#define SIG_FSPICS3_OUT             113
#define SIG_FSPICS4_OUT             114
#define SIG_FSPICS5_OUT             115
#define SIG_FSPIHD_IN               104
#define SIG_FSPIHD_OUT              104
#define SIG_FSPIWP_IN               105
#define SIG_FSPIWP_OUT              105
#define SIG_SPI3_CS1_OUT            72
#define SIG_SPI3_CS2_OUT            127
#define SIG_I2CEXT0_SCL_IN          89
#define SIG_I2CEXT0_SCL_OUT         89
#define SIG_I2CEXT0_SDA_IN          90
#define SIG_I2CEXT0_SDA_OUT         90
#define SIG_I2CEXT1_SCL_IN          91
#define SIG_I2CEXT1_SCL_OUT         91
#define SIG_I2CEXT1_SDA_IN          92
#define SIG_I2CEXT1_SDA_OUT         92
#define SIG_PCNT_SIG_CH0_IN(u)      (33 + 4 * (u))
#define SIG_PCNT_SIG_CH1_IN(u)      (34 + 4 * (u))
#define SIG_PCNT_CTRL_CH0_IN(u)     (35 + 4 * (u))
#define SIG_PCNT_CTRL_CH1_IN(u)     (36 + 4 * (u))
#define SIG_U0RTS_OUT               13
#define SIG_U0CTS_IN                13
#define SIG_U1RTS_OUT               16
#define SIG_U1CTS_IN                16
#define SIG_U2RTS_OUT               19
#define SIG_U2CTS_IN                19
#define SIG_I2S0O_BCK_OUT           22
#define SIG_I2S0O_WS_OUT            24
#define SIG_I2S0O_SD_OUT            25
#define SIG_I2S0I_SD_IN             25
#define SIG_I2S0_MCLK_OUT           23
#define SIG_I2S1_MCLK_OUT           21
#define SIG_I2S1O_BCK_OUT           28
#define SIG_I2S1O_WS_OUT            29
#define SIG_I2S1O_SD_OUT            30
#define SIG_I2S1I_SD_IN             30
#define SIG_PWM0_F0_IN              163
#define SIG_PWM0_CAP0_IN            166
#define SIG_PWM1_F0_IN              172
#define SIG_PWM1_CAP0_IN            175
#define SIG_LCD_PCLK_OUT            154
#define SIG_LCD_H_ENABLE_OUT        150
#define SIG_LCD_H_SYNC_OUT          151
#define SIG_LCD_V_SYNC_OUT          152
#define SIG_LCD_DATA_OUT0           133
#define SIG_CAM_PCLK_IN             149
#define SIG_CAM_V_SYNC_IN           152
#define SIG_CAM_H_ENABLE_IN         150
#define SIG_CAM_H_SYNC_IN           151
#define SIG_CAM_DATA_IN0            133

#endif
