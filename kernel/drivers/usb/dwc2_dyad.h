/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#define DWC2_EP_MAX 7

static const dwc2_controller_t _dwc2_controller[] = {
    { .reg_base = 0x60080000u, .ep_count = 7, .ep_in_count = 5, .ep_fifo_size = 1024 }
};

/* Dyad serializes transfers and polls the device controller from boot_worker. */
static inline void dwc2_dcd_int_enable(uint8_t port) { (void)port; }
static inline void dwc2_dcd_int_disable(uint8_t port) { (void)port; }
extern void ets_delay_us(uint32_t us);
static inline void dwc2_remote_wakeup_delay(void) { ets_delay_us(1000); }
static inline void dwc2_phy_init(dwc2_regs_t *regs, uint8_t phy) { (void)regs; (void)phy; }
static inline void dwc2_phy_update(dwc2_regs_t *regs, uint8_t phy) { (void)regs; (void)phy; }

static inline void dwc2_dyad_pull_override(bool disconnected)
{
    volatile uint32_t *wrap = (volatile uint32_t *)0x60039000u;
    const uint32_t pull_mask = 0x1fu << 12;
    const uint32_t pull_down = (1u << 12) | (1u << 14) | (1u << 16);
    *wrap = (*wrap & ~pull_mask) | (disconnected ? pull_down : 0);
}
