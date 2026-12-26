/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/irq.h>
#include <dyad/time.h>
#include <dyad/sync.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern void gpio_set_dir(int pin, bool output);
extern void gpio_set_pull(int pin, bool pullup, bool pulldown);
extern void gpio_write(int pin, int level);
extern int  gpio_read(int pin);

#define GPIO_EV_MAX 32
static struct dyad_gpio_event ev_q[GPIO_EV_MAX];
static uint32_t ev_head = 0, ev_tail = 0;
static spinlock_t gpio_ev_lock = SPINLOCK_INIT;
static uint32_t gpio_irq_armed_lo = 0, gpio_irq_armed_hi = 0;

static const char *pin_role(int pin)
{
    if (pin < 0 || pin > 48) return "invalid";
    if (pin >= 22 && pin <= 25) return "unbonded";
    if (pin >= 26 && pin <= 37) return "flash_psram";
    if (pin == 0)  return "boot_button";
    if (pin == 3)  return "strapping_reserved";
    if (pin == 19) return "usb_dm";
    if (pin == 20) return "usb_dp";
    if (pin == 21) return "led_rgb";
    if (pin == 43) return "uart0_tx";
    if (pin == 44) return "uart0_rx";
    if (pin == 45 || pin == 46) return "strapping_reserved";
    if (pin == 47 || pin == 48) return "internal_reserved";
    return "free";
}

bool dyad_pin_is_free(int pin)
{
    const char *r = pin_role(pin);
    return r[0] == 'f' && r[1] == 'r' && r[2] == 'e' && r[3] == 'e' && r[4] == '\0';
}

static void gpio_isr(void *arg)
{
    (void)arg;
    uint32_t s0 = REG_READ(GPIO_STATUS_REG);
    uint32_t s1 = REG_READ(GPIO_STATUS1_REG);
    REG_WRITE(GPIO_STATUS_W1TC_REG, s0);
    REG_WRITE(GPIO_STATUS1_W1TC_REG, s1);
    uint64_t ts = (uint64_t)ktime_get_us();
    uint32_t f = spin_lock_irqsave(&gpio_ev_lock);
    for (int p = 0; p < 49; p++) {
        bool hit = (p < 32) ? ((s0 & BIT((uint32_t)p)) != 0) : ((s1 & BIT((uint32_t)(p - 32))) != 0);
        if (!hit) continue;
        struct dyad_gpio_event *e = &ev_q[ev_head % GPIO_EV_MAX];
        e->ts_us = ts;
        e->pin = (uint8_t)p;
        e->level = (uint8_t)(gpio_read(p) ? 1 : 0);
        ev_head++;
        if (ev_head - ev_tail > GPIO_EV_MAX) ev_tail = ev_head - GPIO_EV_MAX;
    }
    spin_unlock_irqrestore(&gpio_ev_lock, f);
}

static int gpio_info_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    if (cmd == DYAD_GPIO_SET_CFG) {
        const struct dyad_gpio_cfg *c = arg;
        if (!dyad_pin_is_free(c->pin)) return -EBUSY;
        gpio_set_dir(c->pin, c->dir != 0);
        gpio_set_pull(c->pin, c->pull == 1, c->pull == 2);
        if (c->flags & BIT(0)) REG_SET_BIT(GPIO_PIN_REG(c->pin), BIT(2));
        else REG_CLR_BIT(GPIO_PIN_REG(c->pin), BIT(2));
        REG_SET_FIELD(IO_MUX_GPIO_REG(c->pin), IO_MUX_DRV_MASK, IO_MUX_DRV_SHIFT, (c->flags >> 2) & 3u);
        return 0;
    }
    if (cmd == DYAD_GPIO_WRITE) {
        const struct dyad_gpio_val *v = arg;
        if (!dyad_pin_is_free(v->pin)) return -EBUSY;
        gpio_write(v->pin, v->level ? 1 : 0);
        return 0;
    }
    if (cmd == DYAD_GPIO_READ) {
        struct dyad_gpio_val *v = arg;
        if (v->pin > 48) return -EINVAL;
        v->level = (uint8_t)(gpio_read(v->pin) ? 1 : 0);
        return 0;
    }
    if (cmd == DYAD_GPIO_SET_IRQ) {
        const struct dyad_gpio_irq_cfg *c = arg;
        if (!dyad_pin_is_free(c->pin) || c->trigger > 5) return -EINVAL;
        uint32_t p = REG_READ(GPIO_PIN_REG(c->pin));
        p &= ~((7u << 7) | (0x1fu << 13));
        p |= ((uint32_t)c->trigger << 7) | (c->trigger ? BIT(13) : 0u);
        REG_WRITE(GPIO_PIN_REG(c->pin), p);
        if (c->pin < 32) {
            if (c->trigger) gpio_irq_armed_lo |= BIT((uint32_t)c->pin);
            else gpio_irq_armed_lo &= ~BIT((uint32_t)c->pin);
        } else {
            if (c->trigger) gpio_irq_armed_hi |= BIT((uint32_t)(c->pin - 32));
            else gpio_irq_armed_hi &= ~BIT((uint32_t)(c->pin - 32));
        }
        return 0;
    }
    if (cmd == DYAD_GPIO_RTC_HOLD) {
        const struct dyad_gpio_val *v = arg;
        if (v->pin > 21) return -EINVAL;
        uint32_t hold_reg = DR_RTCCNTL_BASE + 0x00d8u; /* RTC_CNTL_PAD_HOLD_REG */
        if (v->level) REG_SET_BIT(hold_reg, BIT((uint32_t)v->pin));
        else REG_CLR_BIT(hold_reg, BIT((uint32_t)v->pin));
        return 0;
    }
    return -ENOTTY;
}

static int gpio_info_poll(void *priv, struct vfs_file *f, int events)
{
    (void)priv; (void)f;
    return ((events & DYAD_POLLIN) && ev_head != ev_tail) ? DYAD_POLLIN : 0;
}

static ssize_t gpio_info_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (!buf) return -EINVAL;
    if (n == sizeof(struct dyad_gpio_event)) {
        uint32_t fl = spin_lock_irqsave(&gpio_ev_lock);
        if (ev_head == ev_tail) { spin_unlock_irqrestore(&gpio_ev_lock, fl); return -EAGAIN; }
        memcpy(buf, &ev_q[ev_tail % GPIO_EV_MAX], sizeof(struct dyad_gpio_event));
        ev_tail++;
        spin_unlock_irqrestore(&gpio_ev_lock, fl);
        return (ssize_t)sizeof(struct dyad_gpio_event);
    }
    if (!f || f->pos < 0) return -EINVAL;
    char tmp[1024];
    int pos = 0;
    for (int i = 0; i <= 48 && pos < (int)sizeof(tmp) - 32; i++) {
        const char *role = pin_role(i);
        if (strcmp(role, "unbonded") == 0) continue;
        int rem = (int)sizeof(tmp) - pos;
        int k = snprintf(tmp + pos, (size_t)rem, "%d:%s\n", i, role);
        if (k > 0) pos += (k < rem) ? k : (rem - 1);
    }
    if (f->pos >= pos) return 0;
    size_t cp = MIN(n, (size_t)(pos - f->pos));
    memcpy(buf, tmp + f->pos, cp);
    f->pos += (off_t)cp;
    return (ssize_t)cp;
}

static const struct dev_ops gpio_info_ops = { .read = gpio_info_read, .ioctl = gpio_info_ioctl, .poll = gpio_info_poll };

static int gpio_adv_init(void)
{
    (void)irq_attach_ex(0, ETS_GPIO_INTR_SOURCE, CPU_INT_GPIO, "gpio", gpio_isr, NULL, NULL);
    return dev_register("gpio_info", &gpio_info_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(gpio_adv_init);
