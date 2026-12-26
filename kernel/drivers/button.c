/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <uapi/dyad/ioctl.h>

extern void gpio_set_dir(int pin, bool output);
extern void gpio_set_pull(int pin, bool pullup, bool pulldown);
extern int  gpio_read(int pin);

#define BOOT_BTN_PIN      0
#define BTN_DEBOUNCE_MS   25u
#define BTN_LONG_PRESS_MS 2000u

static spinlock_t btn_lock = SPINLOCK_INIT;
static struct dyad_btn_state btn_st;
static uint64_t press_start_ms = 0;

void button_poll(void)
{
    bool down = (gpio_read(BOOT_BTN_PIN) == 0);
    uint64_t now = ktime_get_ms();
    uint32_t irq = spin_lock_irqsave(&btn_lock);
    if (down && !btn_st.pressed) {
        btn_st.pressed = 1;
        press_start_ms = now;
    } else if (!down && btn_st.pressed) {
        uint32_t dur = (uint32_t)(now - press_start_ms);
        btn_st.pressed = 0;
        if (dur >= BTN_DEBOUNCE_MS) {
            btn_st.press_count++;
            btn_st.last_duration_ms = dur;
            if (dur >= BTN_LONG_PRESS_MS) btn_st.long_press_count++;
        }
    }
    spin_unlock_irqrestore(&btn_lock, irq);
}

static ssize_t btn_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (!buf) return -EINVAL;
    button_poll();
    if (f->pos > 0) return 0;
    uint32_t irq = spin_lock_irqsave(&btn_lock);
    unsigned p = btn_st.pressed ? 1u : 0u;
    spin_unlock_irqrestore(&btn_lock, irq);
    int len = snprintf(buf, n, "%u\n", p);
    if (len < 0) return len;
    len = (int)MIN((size_t)len, n ? n - 1 : 0);
    f->pos += len;
    return len;
}

static int btn_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    button_poll();
    if (cmd == DYAD_BTN_GET_STATE && arg) {
        uint32_t irq = spin_lock_irqsave(&btn_lock);
        *(struct dyad_btn_state *)arg = btn_st;
        spin_unlock_irqrestore(&btn_lock, irq);
        return 0;
    }
    return -ENOTTY;
}

static const struct dev_ops btn_ops = { .read = btn_read, .ioctl = btn_ioctl };

static int btn_dev_init(void)
{
    gpio_set_dir(BOOT_BTN_PIN, false);
    gpio_set_pull(BOOT_BTN_PIN, true, false);
    return dev_register("button", &btn_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(btn_dev_init);
