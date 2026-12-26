/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_DEVMODEL_H
#define DYAD_DEVMODEL_H

#include <dyad/kernel.h>

enum dm_bus_type {
    DM_BUS_PLATFORM = 0,
    DM_BUS_SPI,
    DM_BUS_I2C,
    DM_BUS_USB,
    DM_BUS_SDMMC,
    DM_BUS_INTERNAL,
    DM_BUS_COUNT
};

enum dm_dev_state {
    DM_DEV_UNPROBED = 0,
    DM_DEV_DEFERRED,
    DM_DEV_READY,
    DM_DEV_SUSPENDED,
    DM_DEV_FAULTED,
};

struct dm_device;

struct dm_driver {
    const char *name;
    const char *hw_id;
    enum dm_bus_type bus;
    int (*probe)(struct dm_device *dev);
    int (*remove)(struct dm_device *dev);
    int (*suspend)(struct dm_device *dev);
    int (*resume)(struct dm_device *dev);
    int (*reset)(struct dm_device *dev);
};

struct dm_device {
    char name[24];
    char hw_id[24];
    enum dm_bus_type bus;
    enum dm_dev_state state;
    uint32_t reg_base;
    uint32_t reg_size;
    int16_t  irq_num;
    int16_t  pm_unit;
    uint8_t  dma_id;
    uint8_t  suspend_order;
    uint8_t  fault_count;
    uint8_t  dep_count;
    char     deps[2][16];
    const struct dm_driver *drv;
    void    *priv;
    bool     used;
};

/* Clock framework */
enum dm_clk_id {
    DM_CLK_XTAL = 0,
    DM_CLK_PLL_F160M,
    DM_CLK_PLL_F240M,
    DM_CLK_APB,
    DM_CLK_RC_FAST,
    DM_CLK_RTC_SLOW,
    DM_CLK_COUNT
};

/* Reset controller IDs */
enum dm_rst_id {
    DM_RST_GDMA = 0,
    DM_RST_SPI2,
    DM_RST_SPI3,
    DM_RST_UART1,
    DM_RST_UART2,
    DM_RST_I2C0,
    DM_RST_I2C1,
    DM_RST_I2S0,
    DM_RST_I2S1,
    DM_RST_LCD_CAM,
    DM_RST_RMT,
    DM_RST_PCNT,
    DM_RST_LEDC,
    DM_RST_MCPWM0,
    DM_RST_MCPWM1,
    DM_RST_SDMMC,
    DM_RST_TWAI,
    DM_RST_SARADC,
    DM_RST_USB_OTG,
    DM_RST_UHCI0,
    DM_RST_AES,
    DM_RST_SHA,
    DM_RST_RSA,
    DM_RST_COUNT
};

/* Regulator IDs */
enum dm_reg_id {
    DM_REG_VDD_CORE = 0,
    DM_REG_VDD_RTC,
    DM_REG_VDD_SDIO,
    DM_REG_COUNT
};

void dm_init(void);
int  dm_register_device(const struct dm_device *spec);
int  dm_register_driver(const struct dm_driver *drv);
int  dm_probe_all(void);
int  dm_suspend_all(void);
int  dm_resume_all(void);
struct dm_device *dm_find_device(const char *name);
void dm_report_fault(const char *name, int err);
int  dm_recover_device(const char *name);
int  dm_format_devices(char *buf, size_t n);
int  dm_format_buses(char *buf, size_t n);

uint32_t dm_clk_get_hz(enum dm_clk_id id);
int  dm_clk_enable(enum dm_clk_id id);
int  dm_reset_pulse(enum dm_rst_id id);
int  dm_reg_set_mv(enum dm_reg_id id, uint32_t mv);
uint32_t dm_reg_get_mv(enum dm_reg_id id);

/* Pin control ownership */
int  dm_pinctrl_claim(int pin, const char *owner);
void dm_pinctrl_release(int pin, const char *owner);
const char *dm_pinctrl_owner(int pin);

#endif
