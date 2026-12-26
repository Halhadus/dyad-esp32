/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <dyad/kernel.h>
#include <dyad/gdma.h>
#include "../kernel/arch/xtensa/regs.h"

/* Simulate register effects that the ESP32-S3 QEMU model does not provide. */
static uint32_t registers[0xd0000 / sizeof(uint32_t)];
static unsigned pm_refs;
static bool transfer_started;
static bool transfer_rx;
static uint8_t data[GDMA_BOUNCE_MAX] __attribute__((aligned(32)));

static uint32_t read_reg(uint32_t addr)
{
    assert(addr >= 0x60000000 && addr < 0x600d0000 && !(addr & 3));
    return registers[(addr - 0x60000000) / 4];
}

static void write_reg(uint32_t addr, uint32_t value)
{
    assert(addr >= 0x60000000 && addr < 0x600d0000 && !(addr & 3));
    registers[(addr - 0x60000000) / 4] = value;
    if (addr == TWAI_CMD_REG && (value & BIT(4)))
        registers[(TWAI_STATUS_REG - 0x60000000) / 4] |= BIT(0);
    if (addr == TWAI_CMD_REG && (value & BIT(2)))
        registers[(TWAI_STATUS_REG - 0x60000000) / 4] &= ~BIT(0);
}

#undef REG_READ
#undef REG_WRITE
#undef REG_SET_BIT
#undef REG_CLR_BIT
#define REG_READ(addr) read_reg(addr)
#define REG_WRITE(addr, val) write_reg(addr, val)
#define REG_SET_BIT(addr, bits) write_reg(addr, read_reg(addr) | (bits))
#define REG_CLR_BIT(addr, bits) write_reg(addr, read_reg(addr) & ~(bits))
#include "../kernel/drivers/can.c"
#include "../kernel/drivers/uhci.c"

uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t state) { (void)state; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { return __sync_lock_test_and_set(p, v); }
ktime_t ktime_get_us(void) { return 1000; }
int cpu_id(void) { return 0; }
int pm_runtime_get(unsigned id) { assert(id == DYAD_PM_TWAI); pm_refs++; return 0; }
void pm_runtime_put(unsigned id) { assert(id == DYAD_PM_TWAI && pm_refs > 0); pm_refs--; }
void gpio_route_in(int pin, int sig) { assert(pin == 15 && sig == 116); }
void gpio_route_out(int pin, int sig) { assert(pin == 15 && sig == 116); }
bool dyad_pin_is_free(int pin) { return pin == 15; }
int gdma_alloc_tx(void) { return 0; }
int gdma_alloc_rx(void) { return 0; }
void gdma_free_tx(int ch) { assert(ch == 0 && !transfer_started); }
void gdma_free_rx(int ch) { assert(ch == 0 && !transfer_started); }
void *gdma_alloc_bounce(size_t n) { assert(n == 4); return data; }
void gdma_free_bounce(void *buf) { assert(buf == data); }
int gdma_periph_start(int ch, uint32_t peri, void *rx, size_t rn, const void *tx, size_t tn)
{
    assert(ch == 0 && peri == GDMA_PERI_UHCI0 && read_reg(UHCI_CONF1_REG) == 0);
    assert(!!rx != !!tx);
    transfer_rx = rx != NULL;
    transfer_started = true;
    assert(uhci0_bind_uart(2) == -EBUSY);
    if (rx) {
        assert(rn == 4 && (read_reg(UHCI_CONF0_REG) & BIT(9)) && read_reg(UHCI_PKT_THRES_REG) == 4);
        memcpy(rx, "DYAD", rn);
    } else {
        assert(tn == 4 && memcmp(tx, "DYAD", tn) == 0);
    }
    return 0;
}
int gdma_periph_wait(int ch, bool rx, bool tx)
{
    assert(ch == 0 && rx != tx && rx == transfer_rx && transfer_started);
    transfer_started = false;
    return 0;
}

static void test_twai(void)
{
    struct dyad_twai_cfg cfg = { .bitrate = 500000, .mode = 2, .tx_pin = 15, .rx_pin = 15 };
    struct dyad_twai_frame tx = { .id = 0x123, .dlc = 4, .flags = 4, .data = {1,2,3,4} }, rx;
    assert(can_ioctl(NULL, NULL, DYAD_TWAI_CFG, &cfg) == 0);
    assert(read_reg(TWAI_MODE_REG) == (BIT(3) | BIT(2)) && pm_refs == 1);
    write_reg(TWAI_STATUS_REG, BIT(2));
    assert(can_ioctl(NULL, NULL, DYAD_TWAI_TX, &tx) == 0);
    assert(read_reg(TWAI_CMD_REG) == BIT(4) && can_poll(NULL, NULL, DYAD_POLLIN) == DYAD_POLLIN);
    assert(can_ioctl(NULL, NULL, DYAD_TWAI_RX, &rx) == 0);
    assert(rx.id == tx.id && rx.dlc == tx.dlc && memcmp(rx.data, tx.data, tx.dlc) == 0);
    cfg.tx_pin = 19;
    assert(can_ioctl(NULL, NULL, DYAD_TWAI_CFG, &cfg) == -EBUSY);
    cfg.bitrate = 0;
    assert(can_ioctl(NULL, NULL, DYAD_TWAI_CFG, &cfg) == 0 && pm_refs == 0);
    assert(can_ioctl(NULL, NULL, DYAD_TWAI_TX, &tx) == -EIO);
    printf("[PASS] TWAI MMIO model: self-reception command, TX/RX payload, poll, invalid pin and reset\n");
}

static void test_uhci(void)
{
    char out[4];
    assert(uhci0_bind_uart(1) == 0);
    assert(uhci0_tx(2, "DYAD", 4) == -ENODEV);
    assert(uhci0_tx(1, "DYAD", 4) == 4);
    assert(uhci0_rx(1, out, 4) == 4 && memcmp(out, "DYAD", 4) == 0);
    assert(!(read_reg(UHCI_CONF0_REG) & BIT(9)));
    assert(uhci0_bind_uart(2) == 0);
    assert(uhci0_rx(1, out, 4) == -ENODEV);
    printf("[PASS] UHCI MMIO model: direct mode, per-port ownership, RX EOF threshold and active port switch rejection\n");
}

int main(void)
{
    test_twai();
    test_uhci();
    return 0;
}
