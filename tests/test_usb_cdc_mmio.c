/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <dyad/kernel.h>
#include <dyad/irq.h>
#include "../kernel/arch/xtensa/regs.h"

static uint32_t ena, pending;
static uint8_t fifo[64], out[256];
static unsigned rx_pos, rx_len, tx_count, out_len, packets, waits, irq_depth;
static bool tx_ready = true, stalled, mapped, otg;
static irq_handler_t handler;

static uint32_t read_reg(uint32_t addr)
{
    assert(irq_depth || addr == USB_SJTAG_INT_ST_REG);
    switch (addr) {
    case USB_SJTAG_INT_ST_REG: return ena & pending;
    case USB_SJTAG_INT_ENA_REG: return ena;
    case USB_SJTAG_EP1_CONF_REG:
        return (rx_pos < rx_len ? USB_SJTAG_RX_AVAIL : 0) |
               (tx_ready && tx_count < 64 ? USB_SJTAG_TX_FREE : 0);
    case USB_SJTAG_EP1_REG: assert(rx_pos < rx_len); return fifo[rx_pos++];
    case USB_SJTAG_FRAM_NUM_REG: return 1;
    default: assert(0); return 0;
    }
}

static void write_reg(uint32_t addr, uint32_t value)
{
    assert(irq_depth);
    switch (addr) {
    case USB_SJTAG_INT_ENA_REG: ena = value; break;
    case USB_SJTAG_INT_CLR_REG: pending &= ~value; break;
    case USB_SJTAG_EP1_REG:
        assert(tx_ready && tx_count < 64 && out_len < sizeof(out));
        out[out_len++] = (uint8_t)value;
        tx_count++;
        break;
    case USB_SJTAG_EP1_CONF_REG:
        assert(value == USB_SJTAG_WR_DONE && tx_ready);
        packets++; tx_count = 0; tx_ready = false;
        break;
    default: assert(0);
    }
}

#undef REG_READ
#undef REG_WRITE
#undef REG_SET_BIT
#undef REG_CLR_BIT
#define REG_READ(addr) read_reg(addr)
#define REG_WRITE(addr, value) write_reg(addr, value)
#define REG_SET_BIT(addr, bits) write_reg(addr, read_reg(addr) | (bits))
#define REG_CLR_BIT(addr, bits) write_reg(addr, read_reg(addr) & ~(bits))
#include "../kernel/drivers/usb_cdc.c"

bool usb_otg_active(void) { return otg; }
uint32_t power_get_cpu_mhz(void) { return 80; }
ktime_t ktime_get_us(void) { static ktime_t now; return now += 100; }
uint32_t arch_irq_save(void) { return irq_depth++; }
void arch_irq_restore(uint32_t flags) { assert(irq_depth == flags + 1u); irq_depth = flags; }
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { return __sync_lock_test_and_set(p, v); }
void arch_cpu_relax(void)
{
    assert(!irq_depth);
    waits++;
    if (!stalled) tx_ready = true;
}
int irq_attach_ex(int core, int source, int line, const char *name, irq_handler_t fn, irq_handler_t bottom, void *arg)
{
    assert(core == 0 && source == ETS_USB_SJTAG_SOURCE && line == CPU_INT_USB && irq_line_routable(line) && fn && !bottom);
    handler = fn; mapped = true;
    return 0;
}
void irq_set_source_mask(int core, int source, bool enable)
{
    assert(core == 0 && source == ETS_USB_SJTAG_SOURCE);
    mapped = enable;
}

static void receive_packet(unsigned offset)
{
    assert(rx_pos == rx_len);
    rx_pos = 0; rx_len = sizeof(fifo);
    for (unsigned i = 0; i < rx_len; i++) fifo[i] = (uint8_t)(offset + i + (offset / 64));
    pending |= USB_SJTAG_RX_PKT_INT;
    if (mapped && (ena & pending)) handler(NULL);
}

int main(void)
{
    uint32_t f = arch_irq_save();
    usb_rx_attach_locked();
    usb_driver_ready = true;
    arch_irq_restore(f);
    assert(handler && mapped && (ena & USB_SJTAG_RX_PKT_INT));

    for (unsigned i = 0; i < USB_RX_RING_SIZE; i += 64) receive_packet(i);
    assert(usb_rx_head - usb_rx_tail == USB_RX_RING_SIZE && !(ena & USB_SJTAG_RX_PKT_INT));
    receive_packet(USB_RX_RING_SIZE);
    assert(rx_pos == 0); /* Hardware retains the next packet. */
    uint8_t data[64];
    for (unsigned i = 0; i < USB_RX_RING_SIZE + 64; i += 64) {
        assert(usb_cdc_read_buf(data, sizeof(data)) == sizeof(data));
        for (unsigned j = 0; j < sizeof(data); j++) assert(data[j] == (uint8_t)(i + j + i / 64));
    }
    assert(usb_rx_head == usb_rx_tail && (ena & USB_SJTAG_RX_PKT_INT));
    assert(usb_st.rx_bytes == USB_RX_RING_SIZE + 64);
    usb_rx_head = usb_rx_tail = UINT32_MAX - 10u;
    receive_packet(0);
    assert(usb_cdc_read_buf(data, 64) == 64 && usb_rx_head == usb_rx_tail);

    usb_tx_busy = true;
    assert(usb_cdc_uio_claim(true) == -EBUSY);
    usb_tx_busy = false;
    assert(usb_cdc_uio_claim(true) == 0 && !mapped && !ena);
    assert(usb_cdc_read_buf(data, 64) == 0 && usb_cdc_set_enabled(false) == -EBUSY);
    assert(usb_cdc_uio_claim(false) == 0 && mapped && ena);
    assert(usb_cdc_set_enabled(false) == 0 && !ena);
    assert(usb_cdc_read_buf(data, 64) == 0 && usb_cdc_write("x", 1) == 0);
    assert(usb_cdc_set_enabled(true) == 0 && ena);

    char payload[130];
    for (unsigned i = 0; i < sizeof(payload); i++) payload[i] = (char)i;
    assert(usb_cdc_write(payload, sizeof(payload)) == sizeof(payload));
    assert(out_len == sizeof(payload) && !memcmp(payload, out, out_len) && packets == 3 && waits >= 2);
    assert(usb_cdc_write(payload, 64) == 64 && packets == 5); /* Full packet + ZLP. */
    stalled = true;
    assert(usb_cdc_write("x", 1) == 0 && !usb_tx_busy && !irq_depth);
    puts("[PASS] USB Serial/JTAG RX IRQ ring, wrap, backpressure, ownership, packet TX, ZLP and unlocked timeout");
}
