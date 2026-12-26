/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Stateful Crypto Engines (§28), RNG (§29), Flash/PSRAM (§30) & Block (§31). */
#ifndef DYAD_HW_CRYPTO_H
#define DYAD_HW_CRYPTO_H

#include <dyad/kernel.h>

/* §28 Cryptographic Hardware Framework */
int hcr_caps(uint32_t *engines_out, uint32_t *modes_out);
int hcr_open(uint8_t engine, uint8_t backend, uint8_t mode, uint32_t deadline_us, int pid, uint32_t *sid_out);
int hcr_stream_update(uint32_t sid, uint32_t bytes, bool sg, bool final, uint32_t *done_out);
int hcr_ctx_clone(uint32_t sid, int pid, uint32_t *new_sid);
int hcr_ctx_suspend(uint32_t sid, bool suspend, uint32_t *state_out);
int hcr_ctx_export(uint32_t sid, uint32_t *crc_out);
int hcr_cancel(uint32_t sid);
int hcr_reset_recover(uint8_t engine, uint32_t *resets_out);
int hcr_aead_verify(uint32_t sid, uint32_t expected_tag, uint32_t actual_tag);
int hcr_hmac_key_open(uint8_t key_slot, uint8_t purpose, int pid, uint32_t *kid_out);
int hcr_rsa_modexp(uint32_t base, uint32_t exp, uint32_t mod, uint32_t *out);
int hcr_rsa_modmul(uint32_t a, uint32_t b, uint32_t mod, uint32_t *out);
int hcr_ds_session(uint8_t key_slot, uint32_t param_len, int pid, uint32_t *sid_out);
int hcr_kat_selftest(uint8_t engine, bool *pass_out);
int hcr_scrub_buf(uint8_t *buf, size_t len);

/* §29 RNG & Entropy */
int hcr_rng_policy(uint8_t quality, bool reseed, bool sleep_enter, uint32_t *gen_out);
int hcr_rng_recover(bool compromise, uint32_t *rec_out);

/* §30 SPI Flash & PSRAM */
int hcr_flash_geom(uint32_t *total_b, uint32_t *erase_b, uint32_t *write_gran, uint32_t *chip_id);
int hcr_flash_async_op(uint8_t op, uint32_t off, uint32_t len, uint8_t prio, int pid, uint32_t *oid_out);
int hcr_flash_async_step(uint32_t oid, uint32_t chunk, bool cancel, uint32_t *prog_out, uint32_t *state_out);
int hcr_flash_suspend_ctl(bool suspend, uint32_t *stall_us_out);
int hcr_flash_atomic_rec(uint32_t key, uint32_t val, uint32_t *seq_out);
int hcr_flash_verify(uint32_t expected_crc, uint32_t actual_crc);
int hcr_psram_cal(uint32_t mhz, uint32_t lat_ns, uint32_t *dma_caps_out);

/* §31 Block Device & Storage Primitives */
int hcr_blk_geom(uint32_t dev_id, uint32_t *sec_sz, uint64_t *sec_cnt);
int hcr_blk_submit(uint32_t dev_id, uint64_t lba, uint32_t secs, uint8_t op, uint32_t dl_us, uint8_t hint, int pid, uint32_t *req_out);
int hcr_blk_complete(uint32_t req_id, uint32_t done_secs, uint32_t *rem_out, uint32_t *qdepth_out);
int hcr_blk_drain(uint32_t dev_id, uint32_t *drained_out);
int hcr_blk_cache_ctl(uint32_t dev_id, uint32_t budget_b, bool pin, bool bypass, uint32_t *out);
int hcr_blk_extent_map(uint64_t file_off, uint32_t len, uint64_t *phys_lba_out, uint32_t *mapped_len_out);

void hcr_release_pid(int pid);

#endif
