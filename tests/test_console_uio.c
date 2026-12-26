/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <dyad/kernel.h>

extern void klog_set_console(bool uart0_en, bool usb_en);
extern void klog_get_console(bool *uart0_en, bool *usb_en);
extern void klog_clear(void);

static bool sim_u0_owned, sim_u0_raw, sim_u0_bin;
static bool sim_usb_owned, sim_usb_raw, sim_usb_bin;
static size_t sim_u0_tx, sim_usb_tx;
static uint64_t sim_ms = 100;

int cpu_id(void) { return 0; }
ktime_t ktime_get_us(void) { return (ktime_t)(sim_ms * 1000u); }
uint64_t ktime_get_ms(void) { return sim_ms; }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t f) { (void)f; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }

bool uart0_is_app_owned(void) { return sim_u0_owned; }
bool uart0_is_raw(void) { return sim_u0_raw; }
bool usb_cdc_is_app_owned(void) { return sim_usb_owned; }
bool usb_cdc_is_raw(void) { return sim_usb_raw; }
bool host_channel_is_binary(bool uart) { return uart ? sim_u0_bin : sim_usb_bin; }

int uart0_write(const char *s, size_t n) { (void)s; sim_u0_tx += n; return (int)n; }
int usb_cdc_write_bytes(const char *s, size_t n, bool raw) { (void)s; (void)raw; sim_usb_tx += n; return (int)n; }

int main(void)
{
    bool u = false, s = false;
    klog_get_console(&u, &s);
    assert(u && s);

    /* Default: logs hit both UART0 and USB plus ring buffer */
    klog_write_raw("boot\n", 5);
    assert(sim_u0_tx == 5 && sim_usb_tx == 5);

    /* App-owned UART0: suppressed on UART0, still hits USB and ring */
    sim_u0_owned = true;
    klog_write_raw("app\n", 4);
    assert(sim_u0_tx == 5 && sim_usb_tx == 9);
    sim_u0_owned = false;

    /* Raw UART0 / binary SLIP stream: suppressed on UART0 */
    sim_u0_raw = true;
    klog_write_raw("raw\n", 4);
    assert(sim_u0_tx == 5 && sim_usb_tx == 13);
    sim_u0_raw = false;
    sim_u0_bin = true;
    klog_write_raw("bin\n", 4);
    assert(sim_u0_tx == 5 && sim_usb_tx == 17);
    sim_u0_bin = false;

    /* USB app-owned / raw / binary: suppressed on USB */
    sim_usb_owned = true;
    klog_write_raw("u1\n", 3);
    assert(sim_u0_tx == 8 && sim_usb_tx == 17);
    sim_usb_owned = false;
    sim_usb_raw = true;
    klog_write_raw("u2\n", 3);
    assert(sim_u0_tx == 11 && sim_usb_tx == 17);
    sim_usb_raw = false;
    sim_usb_bin = true;
    klog_write_raw("u3\n", 3);
    assert(sim_u0_tx == 14 && sim_usb_tx == 17);
    sim_usb_bin = false;

    /* Runtime console mask control */
    klog_set_console(false, false);
    klog_write_raw("quiet\n", 6);
    assert(sim_u0_tx == 14 && sim_usb_tx == 17);
    klog_set_console(true, true);

    /* Ring buffer preserved every byte despite console suppression */
    size_t cur = 0;
    char rb[64] = {0};
    size_t got = klog_read(&cur, rb, sizeof(rb) - 1);
    assert(got == strlen("boot\napp\nraw\nbin\nu1\nu2\nu3\nquiet\n"));
    assert(strcmp(rb, "boot\napp\nraw\nbin\nu1\nu2\nu3\nquiet\n") == 0);

    klog_clear();
    cur = 0;
    assert(klog_read(&cur, rb, sizeof(rb)) == 0);

    puts("[PASS] klog console gating (app-owned, raw, binary RPC, runtime mask, lossless ring, clear)");
    return 0;
}
