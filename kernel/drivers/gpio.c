/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include "../arch/xtensa/regs.h"

#ifndef HOST_TEST
extern bool efuse_jtag_uses_strap(void);

uint32_t gpio_strap_reserved_mask(void)
{
    return efuse_jtag_uses_strap() ? BIT(3) : 0u;
}
#endif

int gpio_check_strap_pins(const uint8_t *pins, size_t count)
{
    uint32_t mask = gpio_strap_reserved_mask();
    if (!mask) return 0;
    for (size_t i = 0; i < count; i++)
        if (pins[i] < 32u && (mask & BIT(pins[i]))) return -EBUSY;
    return 0;
}

void gpio_set_dir(int pin, bool output)
{
    if (pin < 0 || pin > 48) return;
    if (pin < 32) {
        if (output) REG_WRITE(GPIO_ENABLE_W1TS_REG, BIT(pin));
        else REG_WRITE(GPIO_ENABLE_W1TC_REG, BIT(pin));
    } else {
        if (output) REG_WRITE(GPIO_ENABLE1_W1TS_REG, BIT(pin - 32));
        else REG_WRITE(GPIO_ENABLE1_W1TC_REG, BIT(pin - 32));
    }
    REG_SET_FIELD(IO_MUX_GPIO_REG(pin), IO_MUX_MCU_SEL_MASK, IO_MUX_MCU_SEL_SHIFT, 1);
    REG_SET_BIT(IO_MUX_GPIO_REG(pin), IO_MUX_FUN_IE);
}

void gpio_set_pull(int pin, bool pullup, bool pulldown)
{
    if (pin < 0 || pin > 48) return;
    uint32_t r = IO_MUX_GPIO_REG(pin);
    REG_CLR_BIT(r, IO_MUX_FUN_WPU | IO_MUX_FUN_WPD);
    if (pullup) REG_SET_BIT(r, IO_MUX_FUN_WPU);
    if (pulldown) REG_SET_BIT(r, IO_MUX_FUN_WPD);
}

void gpio_set_open_drain(int pin, bool enable)
{
    if (pin < 0 || pin > 48) return;
    if (enable) REG_SET_BIT(GPIO_PIN_REG(pin), BIT(2));
    else REG_CLR_BIT(GPIO_PIN_REG(pin), BIT(2));
}

void gpio_write(int pin, int level)
{
    if (pin < 0 || pin > 48) return;
    if (pin < 32)
        REG_WRITE(level ? GPIO_OUT_W1TS_REG : GPIO_OUT_W1TC_REG, BIT(pin));
    else
        REG_WRITE(level ? GPIO_OUT1_W1TS_REG : GPIO_OUT1_W1TC_REG, BIT(pin - 32));
}

int gpio_read(int pin)
{
    if (pin < 0 || pin > 48) return 0;
    if (pin < 32) return (REG_READ(GPIO_IN_REG) >> pin) & 1;
    return (REG_READ(GPIO_IN1_REG) >> (pin - 32)) & 1;
}

void gpio_route_out(int pin, int sig)
{
    if (pin < 0 || pin > 48) return;
    REG_WRITE(GPIO_FUNC_OUT_SEL_REG(pin), (uint32_t)sig | (sig == SIG_GPIO_OUT_IDX ? BIT(10) : 0));
    gpio_set_dir(pin, true);
}

void gpio_route_in(int pin, int sig)
{
    if (pin < 0 || pin > 48 || sig < 0 || sig > 255) return;
    REG_SET_FIELD(IO_MUX_GPIO_REG(pin), IO_MUX_MCU_SEL_MASK, IO_MUX_MCU_SEL_SHIFT, 1);
    REG_SET_BIT(IO_MUX_GPIO_REG(pin), IO_MUX_FUN_IE);
    REG_WRITE(GPIO_FUNC_IN_SEL_REG(sig), (uint32_t)(pin | (1u << 7)));
}
