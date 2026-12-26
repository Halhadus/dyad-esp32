/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/sync.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern uint8_t rom_chip_i2c_readReg(uint8_t block, uint8_t host_id, uint8_t reg_add);
extern void    rom_chip_i2c_writeReg(uint8_t block, uint8_t host_id, uint8_t reg_add, uint8_t data);

static spinlock_t rtc_i2c_lock = SPINLOCK_INIT;

#define SENS_SAR_I2C_CTRL_REG          (DR_SENS_BASE + 0x0058u)
#define SENS_SAR_PERI_CLK_GATE_CONF_REG (DR_SENS_BASE + 0x0104u)
#define SENS_RTC_I2C_CLK_EN            BIT(27)
#define SENS_SAR_I2C_START             BIT(28)
#define SENS_SAR_I2C_START_FORCE       BIT(29)
#define SENS_SAR_I2C_WRITE             BIT(27)
#define SENS_SAR_I2C_MASTER_FIELDS     (0xffu | (0xffu << 11) | (0xffu << 19) | SENS_SAR_I2C_WRITE)

#define RTC_I2C_MS_MODE                BIT(2)
#define RTC_I2C_CLK_GATE_EN            BIT(29)
#define RTC_I2C_I2CCLK_EN              BIT(31)
#define RTC_I2C_INT_ARB_LOST           BIT(1)
#define RTC_I2C_INT_TRANS_COMP         BIT(3)
#define RTC_I2C_INT_TIMEOUT            BIT(4)
#define RTC_I2C_INT_ACK_ERR            BIT(5)
#define RTC_I2C_INT_RX_DATA            BIT(6)
#define RTC_I2C_INT_TX_DATA            BIT(7)
#define RTC_I2C_INT_ALL                0x1ffu

#define RTC_I2C_OP_RSTART              (0u << 11)
#define RTC_I2C_OP_WRITE               (1u << 11)
#define RTC_I2C_OP_READ                (2u << 11)
#define RTC_I2C_OP_STOP                (3u << 11)
#define RTC_I2C_CMD_ACK_CHECK          BIT(8)
#define RTC_I2C_CMD_NACK               BIT(10)

/* The RTC controller takes master address and data from SENS, not its slave data register. */
int rtc_i2c_xfer(uint8_t dev_addr, uint8_t reg_addr, uint8_t *val, bool write)
{
    if (!val || dev_addr > 0x7fu) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&rtc_i2c_lock);
    REG_SET_BIT(SENS_SAR_PERI_CLK_GATE_CONF_REG, SENS_RTC_I2C_CLK_EN);
    REG_WRITE(RTC_I2C_CTRL_REG, RTC_I2C_I2CCLK_EN | RTC_I2C_CLK_GATE_EN | RTC_I2C_MS_MODE);
    REG_WRITE(RTC_I2C_SCL_LOW_REG, 200u);
    REG_WRITE(RTC_I2C_SCL_HIGH_REG, 200u);
    REG_WRITE(RTC_I2C_SDA_DUTY_REG, 50u);
    REG_WRITE(RTC_I2C_SCL_START_REG, 100u);
    REG_WRITE(RTC_I2C_SCL_STOP_REG, 220u);
    REG_WRITE(RTC_I2C_TO_REG, 10000u);

    /* The controller starts at CMD0 for writes and at CMD2 for reads. */
    if (write) {
        REG_WRITE(RTC_I2C_CMD_REG(0), RTC_I2C_OP_WRITE | RTC_I2C_CMD_ACK_CHECK | 3u);
        REG_WRITE(RTC_I2C_CMD_REG(1), RTC_I2C_OP_STOP);
    } else {
        REG_WRITE(RTC_I2C_CMD_REG(2), RTC_I2C_OP_WRITE | RTC_I2C_CMD_ACK_CHECK | 2u);
        REG_WRITE(RTC_I2C_CMD_REG(3), RTC_I2C_OP_RSTART);
        REG_WRITE(RTC_I2C_CMD_REG(4), RTC_I2C_OP_WRITE | RTC_I2C_CMD_ACK_CHECK | 1u);
        REG_WRITE(RTC_I2C_CMD_REG(5), RTC_I2C_OP_READ | RTC_I2C_CMD_NACK | 1u);
        REG_WRITE(RTC_I2C_CMD_REG(6), RTC_I2C_OP_STOP);
    }

    uint32_t start = SENS_SAR_I2C_START_FORCE | SENS_SAR_I2C_START;
    uint32_t ctrl = REG_READ(SENS_SAR_I2C_CTRL_REG) & ~(SENS_SAR_I2C_MASTER_FIELDS | start);
    ctrl |= (uint32_t)dev_addr | ((uint32_t)reg_addr << 11);
    if (write) ctrl |= SENS_SAR_I2C_WRITE | ((uint32_t)*val << 19);
    REG_WRITE(RTC_I2C_INT_CLR_REG, RTC_I2C_INT_ALL);
    REG_WRITE(SENS_SAR_I2C_CTRL_REG, ctrl | SENS_SAR_I2C_START_FORCE);
    REG_WRITE(SENS_SAR_I2C_CTRL_REG, ctrl | start);
    uint8_t data = 0;
    bool received = false;
    int rc = -ETIMEDOUT;
    for (uint32_t spins = 50000u; spins; spins--) {
        uint32_t raw = REG_READ(RTC_I2C_INT_RAW_REG);
        if (raw & RTC_I2C_INT_TIMEOUT) break;
        if (raw & (RTC_I2C_INT_ARB_LOST | RTC_I2C_INT_ACK_ERR)) {
            rc = -EIO;
            break;
        }
        if (!write && (raw & RTC_I2C_INT_RX_DATA)) {
            data = (uint8_t)REG_READ(RTC_I2C_DATA_REG);
            received = true;
            REG_WRITE(RTC_I2C_INT_CLR_REG, RTC_I2C_INT_RX_DATA);
        }
        if (write && (raw & RTC_I2C_INT_TX_DATA))
            REG_WRITE(RTC_I2C_INT_CLR_REG, RTC_I2C_INT_TX_DATA);
        if (raw & RTC_I2C_INT_TRANS_COMP) {
            rc = (write || received) ? 0 : -EIO;
            break;
        }
    }
    REG_WRITE(SENS_SAR_I2C_CTRL_REG, ctrl);
    REG_WRITE(RTC_I2C_INT_CLR_REG, RTC_I2C_INT_ALL);
    if (!rc && !write) *val = data;
    spin_unlock_irqrestore(&rtc_i2c_lock, f);
    return rc;
}

static int rtc_i2c_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_RTC_I2C_XFER && arg) {
        struct dyad_rtc_i2c_xfer *x = arg;
        return rtc_i2c_xfer(x->dev_addr, x->reg_addr, &x->val, x->rw != 0);
    }
    return -ENOTTY;
}

static ssize_t analog_i2c_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (!buf || !n || f->pos > 0) return 0;
    uint8_t *out = buf;
    out[0] = rom_chip_i2c_readReg(0x69, 1, 0);
    f->pos += 1;
    return 1;
}

static int analog_i2c_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_RTC_I2C_XFER && arg) {
        struct dyad_rtc_i2c_xfer *x = arg;
        if (x->rw) rom_chip_i2c_writeReg(x->dev_addr, 1, x->reg_addr, x->val);
        else x->val = rom_chip_i2c_readReg(x->dev_addr, 1, x->reg_addr);
        return 0;
    }
    return -ENOTTY;
}

static const struct dev_ops rtc_i2c_ops = { .ioctl = rtc_i2c_ioctl };
static const struct dev_ops analog_i2c_ops = { .read = analog_i2c_read, .ioctl = analog_i2c_ioctl };

static int i2c_int_init(void)
{
    dev_register("i2c_rtc", &rtc_i2c_ops, NULL, DEV_F_LOCAL_ONLY);
    dev_register("i2c_analog", &analog_i2c_ops, NULL, DEV_F_LOCAL_ONLY);
    return 0;
}
driver_initcall(i2c_int_init);
