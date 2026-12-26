/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern void gpio_route_out(int pin, int sig);

static spinlock_t led_lock = SPINLOCK_INIT;

static struct dyad_led state = { 0, 16, 32, 3, 1000, 0 };
static bool led_user_owned;

bool led_is_user_owned(void)
{
    return led_user_owned;
}

static uint32_t ws2812_bit_symbol(bool one)
{
    /* 10 MHz channel clock (100 ns/tick): T0H=300 T0L=900, T1H=800 T1L=400 ns. */
    if (one) return (1u << 15) | 8u | (4u << 16);
    return (1u << 15) | 3u | (9u << 16);
}

static void led_pin_park_low(void)
{
    REG_WRITE(GPIO_OUT_W1TC_REG, BIT(CONFIG_PIN_LED_RGB));
    gpio_route_out(CONFIG_PIN_LED_RGB, SIG_GPIO_OUT_IDX);
}

void led_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    pm_runtime_get(DYAD_PM_RMT);
    uint32_t irq = spin_lock_irqsave(&led_lock);
    state.r = r; state.g = g; state.b = b;
    bool rgb_order = (state.flags & BIT(0)) != 0;

    led_pin_park_low();
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_CLK_EN_RMT);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_RMT);
    memw();
    /* APB source, SCLK_DIV_NUM=0, SCLK_ACTIVE, CLK_EN, direct RAM access. */
    REG_WRITE(RMT_SYS_CONF_REG, BIT(31) | BIT(26) | (1u << 24) | BIT(0));

    uint32_t word = rgb_order
        ? (((uint32_t)r << 16) | ((uint32_t)g << 8) | b)
        : (((uint32_t)g << 16) | ((uint32_t)r << 8) | b);
    uint32_t apb_hz = power_get_apb_hz();
    uint32_t div = (apb_hz + 5000000u) / 10000000u;
    if (div < 1u) div = 1u;
    if (div > 255u) div = 255u;
    uint32_t conf = (div << 8) | (1u << 16) | BIT(6); /* 10 MHz (100 ns/tick), 1 block, idle low */
    REG_WRITE(RMT_CH0CONF0_REG, conf | BIT(1) | BIT(2));
    REG_WRITE(RMT_CH0CONF0_REG, conf | BIT(24));
    for (int i = 23; i >= 0; i--)
        REG_WRITE(RMT_MEM_BASE + (uint32_t)(23 - i) * 4u,
                  ws2812_bit_symbol(((word >> i) & 1u) != 0));
    REG_WRITE(RMT_MEM_BASE + 24u * 4u, 0u);
    REG_WRITE(RMT_INT_CLR_REG, BIT(0));
    memw();

    gpio_route_out(CONFIG_PIN_LED_RGB, SIG_RMT_OUT0);
    REG_WRITE(RMT_CH0CONF0_REG, conf | BIT(0) | BIT(24));
    for (unsigned spins = 0; spins < 50000u; spins++)
        if (REG_READ(RMT_INT_RAW_REG) & BIT(0)) break;
    REG_WRITE(RMT_INT_CLR_REG, BIT(0));
    udelay(300);
    led_pin_park_low();

    spin_unlock_irqrestore(&led_lock, irq);
    pm_runtime_put(DYAD_PM_RMT);
}

static int led_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    if (cmd == DYAD_LED_GET) {
        uint32_t irq = spin_lock_irqsave(&led_lock);
        *(struct dyad_led *)arg = state;
        spin_unlock_irqrestore(&led_lock, irq);
        return 0;
    }
    if (cmd != DYAD_LED_SET) return -ENOTTY;
    const struct dyad_led *l = arg;
    uint32_t irq = spin_lock_irqsave(&led_lock);
    state = *l;
    led_user_owned = true;
    spin_unlock_irqrestore(&led_lock, irq);
    led_set_rgb(l->r, l->g, l->b);
    return 0;
}

static const struct dev_ops led_ops = { .ioctl = led_ioctl };

static int led_dev_init(void)
{
    return dev_register("led", &led_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(led_dev_init);
