/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HOST_TEST 1
#include <dyad/hw_pwr.h>
#include <dyad/hw_crypto.h>
#include <dyad/hw_ioext.h>
#include <dyad/hw_busext.h>

uint64_t ktime_get_us(void) { static uint64_t t = 10000; t += 100; return t; }
void *kzalloc(size_t n, uint32_t fl) { (void)fl; return calloc(1, n); }
void kfree(void *p) { free(p); }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t s) { (void)s; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }

int main(void)
{
    uint32_t id = 0, id2 = 0, o0 = 0, o1 = 0, o2 = 0, o3 = 0;
    uint64_t u64 = 0;
    bool b = false;

    /* 1. hw_pwr */
    assert(hpwr_ulp_caps(&o0, &o1, &o2) == 0 && o0 == 8192);
    assert(hpwr_ulp_open(0, 1000, false, 10, &id) == 0);
    assert(hpwr_ulp_run(id, true, 500, &o0) == -EINVAL); /* no program loaded */
    assert(hpwr_ulp_load(id, 0, 256, 0xabcd, 1) == 0);
    assert(hpwr_ulp_run(id, true, 500, &o0) == 0 && o0 == 1);
    assert(hpwr_ulp_mbox_push(id, 42, 1, &o0) == 0 && o0 == 1);
    assert(hpwr_ulp_mbox_pop(id, &o0, &o1) == 0 && o0 == 42);
    assert(hpwr_ulp_stop_fence(id, &o0) == 0 && o0 == 1);
    assert(hpwr_ulp_sensor_push(1234, 999, &o0) == 0 && o0 == 1);
    assert(hpwr_ulp_res_reserve(0x3, 0x1, true, 10) == 0);
    assert(hpwr_ulp_res_reserve(0x1, 0x0, false, 11) == -EBUSY);
    assert(hpwr_ulp_wake_cfg(50, 100, 1000, &b) == 0 && b);
    assert(hpwr_ulp_wake_cfg(50, 100, 1020, &b) == 0 && !b);
    assert(hpwr_constraint_open(160, 100, 0, 10, &id) == 0);
    assert(hpwr_dfs_admit(80, 40, &o0, &o1) == 0 && o0 == 160);
    assert(hpwr_energy_cfg(50, 100) == 0);
    assert(hpwr_energy_charge(0, 120, true, &o0, &b) == 0 && o0 == 0 && b);
    assert(hpwr_sleep_inhib_open(500, true, false, 10, &id) == 0);
    assert(hpwr_sleep_prepare(0x1, 0x3, 0x0, &o0) == -EBUSY);
    assert(hpwr_sleep_inhib_query(600, &o0) == 0 && o0 == 0);
    assert(hpwr_sleep_prepare(0x1, 0x3, 0x0, &o0) == 0);
    assert(hpwr_ext_pwr_seq(1, true, 0, 10) == -EINVAL);
    assert(hpwr_ext_pwr_seq(0, true, 0, 10) == 0);
    assert(hpwr_ext_pwr_seq(1, true, 0, 10) == 0);
    assert(hpwr_wdt_open(0, 1000, 2000, 100, 0, 10, &id) == 0);
    assert(hpwr_wdt_feed(id, 500, &b) == 0 && !b);
    assert(hpwr_wdt_feed(id, 520, &b) == -EINVAL); /* too early */
    assert(hpwr_wdt_feed(id, 1600, &b) == 0 && b);  /* pre-timeout */
    assert(hpwr_therm_cfg(1, 50, 10, &id) == 0);
    int32_t tc = 0;
    assert(hpwr_therm_sample(200, 1000, &tc, &b) == 0 && tc > 50 && b);
    assert(hpwr_cfg_budget(32, 2048, 8192, true, false) == 0);
    assert(hpwr_model_open(2, 10, 20, 10, &id) == 0);
    assert(hpwr_model_step(id, 5, &o0) == 0 && o0 == 5);
    assert(hpwr_perf_ctrl(0, true, 100, &o0) == 0 && o0 == 100);
    hpwr_release_pid(10);

    /* 2. hw_crypto */
    assert(hcr_caps(&o0, &o1) == 0 && o0 == 0x3fu);
    assert(hcr_open(0, 0, 1, 1000, 10, &id) == 0);
    assert(hcr_stream_update(id, 32, true, false, &o0) == 0 && o0 == 32);
    assert(hcr_ctx_clone(id, 10, &id2) == 0);
    assert(hcr_ctx_suspend(id, true, &o0) == 0 && o0 == 1);
    assert(hcr_stream_update(id, 16, false, false, &o0) == -EBUSY);
    assert(hcr_ctx_export(id, &o0) == 0);
    assert(hcr_cancel(id2) == 0);
    assert(hcr_stream_update(id2, 16, false, false, &o0) == -ECANCELED);
    assert(hcr_aead_verify(id, 0x11, 0x22) == -EBADMSG);
    assert(hcr_aead_verify(id, 0x11, 0x11) == 0);
    assert(hcr_hmac_key_open(0, 1, 10, &o0) == 0);
    assert(hcr_hmac_key_open(0, 1, 11, &o0) == -EBUSY);
    assert(hcr_rsa_modexp(2, 10, 1000, &o0) == 0 && o0 == 24);
    assert(hcr_rsa_modmul(25, 40, 997, &o0) == 0 && o0 == 3);
    assert(hcr_kat_selftest(3, &b) == 0 && b);
    uint8_t secbuf[8] = {1,2,3,4,5,6,7,8};
    assert(hcr_scrub_buf(secbuf, sizeof(secbuf)) == 0 && secbuf[7] == 0);
    assert(hcr_rng_policy(2, true, false, &o0) == 0 && o0 == 2);
    assert(hcr_rng_recover(true, &o0) == 0 && o0 == 1);
    assert(hcr_flash_geom(&o0, &o1, &o2, &o3) == 0 && o1 == 4096);
    assert(hcr_flash_async_op(1, 0x1000, 512, 1, 10, &id) == 0);
    assert(hcr_flash_async_step(id, 256, false, &o0, &o1) == 0 && o0 == 256 && o1 == 1);
    assert(hcr_flash_async_step(id, 256, false, &o0, &o1) == 0 && o0 == 512 && o1 == 2);
    assert(hcr_flash_atomic_rec(7, 99, &o0) == 0 && o0 == 1);
    assert(hcr_psram_cal(80, 12, &o0) == 0 && o0 == 3);
    assert(hcr_blk_submit(0, 10, 8, 0, 5000, 1, 10, &id) == 0);
    assert(hcr_blk_complete(id, 4, &o0, &o1) == 0 && o0 == 4 && o1 == 1);
    assert(hcr_blk_complete(id, 4, &o0, &o1) == 0 && o0 == 0 && o1 == 0);
    assert(hcr_blk_extent_map(1024, 600, &u64, &o0) == 0 && u64 == 258 && o0 == 1024);
    hcr_release_pid(10);

    /* 3. hw_ioext */
    assert(hio_disp_cfg(1, 16000000, 80000, 1, 1, &o0) == 0 && o0 == 200000);
    assert(hio_disp_fb(1, 0x3fc90000, false, 200, &o0) == 0);
    assert(hio_disp_xfer(1, 0, 0, 320, 240, false, false, &o0) == 0 && o0 == 1);
    assert(hio_cam_queue(1, 3, 1, false, &o0) == 0 && o0 == 3);
    assert(hio_can_timing(500000, 1, &o0, &o1) == 0 && o0 == 500000);
    assert(hio_sdio_cmd53(1, 0, 512, true, &o0) == 0 && o0 == 512);
    assert(hio_usbd_ctl(4, 0, 256, &o0) == 0 && o0 == 256);
    assert(hio_usbh_sched(1000, 500, false, &o0) == 0 && o0 == 11000);
    assert(hio_usbjtag_io(64, true, true, true, &o0) == 0 && o0 == 64);
    assert(hio_rf_ctl(3, 0, 0, &o0) == 0 && o0 == 1);
    assert(hio_ble_hci_meta(7500, 1, false, &o0) == 0 && o0 == 1);

    /* 4. hw_busext */
    assert(hbx_spi_xfer_adv(2, 13, true, true, &o0) == 0 && o0 == 1);
    assert(hbx_i2c_probe(0, 0x50, &o0) == 0 && o0 == 1);
    assert(hbx_uhci_op(0, 0, 10, &o0) == 0);
    assert(hbx_uhci_op(0, 0, 11, &o0) == -EBUSY);
    assert(hbx_adc_cal(0, 4096, 0, 20, &o0) == 0 && o0 == 8);
    assert(hbx_touch_read(1, 5000, 100, &o0, &o1) == 0 && o0 == 5000 && o1 == 0);
    assert(hbx_touch_read(1, 4500, 200, &o0, &o1) == 0 && o1 == 500);
    assert(hbx_ledc_bind(0, 1, &o0) == 0 && o0 == 1);
    assert(hbx_pcnt_adv(0, 1000, 50, false, &o0) == 0 && o0 == 50000);
    assert(hbx_i2s_clk(0, 48000, 256, 0, &o0) == 0);
    assert(hbx_audio_handoff(0, 1, 2, &o0) == 0 && o0 == 1);
    hbx_release_pid(10);

    printf("[PASS] ext4 (hw_pwr, hw_crypto, hw_ioext, hw_busext — all stateful checks PASS)\n");
    return 0;
}
