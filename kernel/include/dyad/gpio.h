/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_GPIO_H
#define DYAD_GPIO_H

#include <dyad/kernel.h>

/* Usable GPIO masks on ESP32-S3FH4R2 (excluding 0=boot, 45/46=strapping, 19/20=USB, 21=LED,
 * 22..25=unbonded, 26..37=flash/PSRAM, 43/44=UART0, 47/48=internal reserved).
 * The low mask also excludes pins reserved by the active strapping configuration. */
#define S3FH4R2_USER_MASK_LO  0x0007fffeu /* GPIO 1..18 before strap exclusions */
#define S3FH4R2_USER_MASK_HI  0x000007c0u /* GPIO 38..42 */

#ifdef HOST_TEST
static inline uint32_t gpio_strap_reserved_mask(void) { return 0u; }
#else
uint32_t gpio_strap_reserved_mask(void);
#endif

static inline bool gpio_pin_is_strap_reserved(unsigned pin)
{
    return pin < 32u && (gpio_strap_reserved_mask() & BIT(pin)) != 0u;
}

static inline uint32_t gpio_user_mask_lo(void)
{
    return S3FH4R2_USER_MASK_LO & ~gpio_strap_reserved_mask();
}

int gpio_check_strap_pins(const uint8_t *pins, size_t count);
bool dyad_pin_is_free(int pin);

void gpio_set_dir(int pin, bool output);
void gpio_set_pull(int pin, bool pullup, bool pulldown);
void gpio_set_open_drain(int pin, bool enable);
void gpio_write(int pin, int level);
int gpio_read(int pin);
void gpio_route_out(int pin, int sig);
void gpio_route_in(int pin, int sig);

#endif
