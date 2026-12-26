/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Crypto (§28), RNG (§29), Flash/PSRAM (§30), Block (§31), WDT/Brownout/Fault (§32),
 * Thermal (§33), and eFuse/Silicon (§34) capability primitives. */
#ifndef DYAD_CAP_SEC_STORE_H
#define DYAD_CAP_SEC_STORE_H

#include <dyad/kernel.h>

/* §28 Crypto Session & Key Lifecycle */
struct dyad_crypto_session {
    uint32_t gen;
    uint16_t alg;
    uint16_t mode;
    uint32_t key_id;
    uint32_t align_req;
    uint32_t bytes_done;
    uint8_t  in_place_ok;
    uint8_t  sensitive;
    uint8_t  aead_ok;
    uint8_t  active;
};
int  crypto_sess_open(struct dyad_crypto_session *s, uint16_t alg, uint16_t mode, uint32_t key_id, bool sensitive);
int  crypto_sess_check_align(const struct dyad_crypto_session *s, uintptr_t in_addr, uintptr_t out_addr);
int  crypto_sess_close(struct dyad_crypto_session *s);

/* §29 RNG & Entropy Accounting */
struct dyad_rng_acct {
    uint32_t avail_bits;
    uint32_t max_bits;
    uint32_t extracted_bytes;
    uint32_t health_fails;
    uint8_t  pred_resist;
    uint8_t  active_src;
    uint16_t reserved;
};
int  rng_acct_add(struct dyad_rng_acct *a, uint32_t bits);
int  rng_acct_take(struct dyad_rng_acct *a, uint32_t bytes, bool nonblock);

/* §30 Flash & PSRAM */
struct dyad_flash_region {
    uint32_t base;
    uint32_t size;
    uint32_t erase_sz;
    uint32_t write_gran;
    uint32_t wear_erases;
    uint32_t mmap_refs;
    uint8_t  encrypted;
    uint8_t  reserved[3];
};
int  flash_region_check_erase(const struct dyad_flash_region *r, uint32_t off, uint32_t len);
int  flash_region_check_write(const struct dyad_flash_region *r, uint32_t off, uint32_t len);
int  flash_region_record_erase(struct dyad_flash_region *r, uint32_t blocks);

/* §31 Block Device Extended */
struct dyad_blk_lease {
    uint64_t lba_start;
    uint64_t lba_count;
    int32_t  owner_pid;
    uint8_t  exclusive_wr;
    uint8_t  cache_bypass;
    uint8_t  fua;
    uint8_t  faulted;
    uint32_t gen;
};
int  blk_lease_check_io(const struct dyad_blk_lease *l, uint64_t lba, uint32_t cnt, bool is_write, int pid);
int  blk_split_count(uint32_t total_blocks, uint32_t max_per_req);

/* §32 Watchdog, Brownout & Fault Escalation */
enum dyad_fault_action { FLT_RETRY = 0, FLT_RESET_DEV = 1, FLT_QUARANTINE = 2, FLT_PANIC = 3 };
struct dyad_fault_policy {
    uint8_t  retries;
    uint8_t  max_retries;
    uint8_t  quarantined;
    uint8_t  safe_state;
    uint32_t gen;
};
enum dyad_fault_action fault_escalate(struct dyad_fault_policy *fp);

/* §33 Thermal Management */
struct dyad_thermal_zone {
    int16_t  trip_warn_c10;
    int16_t  trip_crit_c10;
    int16_t  hyst_c10;
    uint8_t  throttled;
    uint8_t  emergency;
    uint32_t accel_duty_pct;
};
int  thermal_zone_update(struct dyad_thermal_zone *z, int16_t temp_c10);

/* §34 eFuse & Silicon Capability */
struct dyad_efuse_field {
    uint16_t block;
    uint16_t bit_off;
    uint16_t bit_len;
    uint8_t  read_only;
    uint8_t  purpose;
};
int  efuse_check_provision(const struct dyad_efuse_field *f, bool want_write);
bool efuse_fw_compat(uint16_t fw_min_rev, uint16_t chip_rev);

#endif
