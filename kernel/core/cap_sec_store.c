/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/cap_sec_store.h>

/* ---- §28 Crypto ---- */
int crypto_sess_open(struct dyad_crypto_session *s, uint16_t alg, uint16_t mode, uint32_t key_id, bool sensitive)
{
    if (!s) return -EINVAL;
    memset(s, 0, sizeof(*s));
    s->gen = 1u; s->alg = alg; s->mode = mode; s->key_id = key_id;
    s->align_req = 4u; s->in_place_ok = 1u; s->sensitive = sensitive ? 1u : 0u;
    s->aead_ok = (mode == 6u) ? 1u : 0u;
    s->active = 1u;
    return 0;
}

int crypto_sess_check_align(const struct dyad_crypto_session *s, uintptr_t in_addr, uintptr_t out_addr)
{
    if (!s || !s->active) return -EINVAL;
    if (s->align_req > 1u && ((in_addr % s->align_req) != 0u || (out_addr % s->align_req) != 0u))
        return -EINVAL;
    return 0;
}

int crypto_sess_close(struct dyad_crypto_session *s)
{
    if (!s) return -EINVAL;
    explicit_bzero(s, sizeof(*s));
    return 0;
}

/* ---- §29 RNG ---- */
int rng_acct_add(struct dyad_rng_acct *a, uint32_t bits)
{
    if (!a) return -EINVAL;
    uint32_t sum = a->avail_bits + bits;
    a->avail_bits = (sum < a->avail_bits || sum > a->max_bits) ? a->max_bits : sum;
    return 0;
}

int rng_acct_take(struct dyad_rng_acct *a, uint32_t bytes, bool nonblock)
{
    (void)nonblock;
    if (!a || !bytes) return -EINVAL;
    uint32_t need = bytes > (UINT32_MAX / 8u) ? UINT32_MAX : (bytes * 8u);
    if (a->pred_resist || a->avail_bits < need)
        return -EAGAIN;
    a->avail_bits -= need;
    a->extracted_bytes += bytes;
    return 0;
}

/* ---- §30 Flash & PSRAM ---- */
int flash_region_check_erase(const struct dyad_flash_region *r, uint32_t off, uint32_t len)
{
    if (!r || !r->erase_sz || !len) return -EINVAL;
    if ((off % r->erase_sz) != 0u || (len % r->erase_sz) != 0u) return -EINVAL;
    if (off > r->size || len > r->size - off) return -ERANGE;
    return 0;
}

int flash_region_check_write(const struct dyad_flash_region *r, uint32_t off, uint32_t len)
{
    if (!r || !r->write_gran || !len) return -EINVAL;
    if ((off % r->write_gran) != 0u || (len % r->write_gran) != 0u) return -EINVAL;
    if (r->encrypted && (off % 16u != 0u || len % 16u != 0u)) return -EINVAL;
    if (off > r->size || len > r->size - off) return -ERANGE;
    return 0;
}

int flash_region_record_erase(struct dyad_flash_region *r, uint32_t blocks)
{
    if (!r) return -EINVAL;
    r->wear_erases += blocks;
    return 0;
}

/* ---- §31 Block ---- */
int blk_lease_check_io(const struct dyad_blk_lease *l, uint64_t lba, uint32_t cnt, bool is_write, int pid)
{
    if (!l || l->faulted) return -ENODEV;
    if (lba < l->lba_start || cnt > l->lba_count || (lba - l->lba_start) > l->lba_count - cnt)
        return -ERANGE;
    if (is_write && l->exclusive_wr && l->owner_pid != pid) return -EACCES;
    return 0;
}

int blk_split_count(uint32_t total_blocks, uint32_t max_per_req)
{
    if (!total_blocks || !max_per_req) return 0;
    uint32_t q = total_blocks / max_per_req;
    if (total_blocks % max_per_req) q++;
    return (q > (uint32_t)INT32_MAX) ? INT32_MAX : (int)q;
}

/* ---- §32 Fault Escalation ---- */
enum dyad_fault_action fault_escalate(struct dyad_fault_policy *fp)
{
    if (!fp) return FLT_PANIC;
    if (fp->retries < fp->max_retries) {
        fp->retries++;
        return fp->retries == 1u ? FLT_RETRY : FLT_RESET_DEV;
    }
    fp->quarantined = 1u;
    fp->safe_state = 1u;
    return FLT_QUARANTINE;
}

/* ---- §33 Thermal ---- */
int thermal_zone_update(struct dyad_thermal_zone *z, int16_t temp_c10)
{
    if (!z) return -EINVAL;
    if (temp_c10 >= z->trip_crit_c10) {
        z->emergency = 1u; z->throttled = 1u; z->accel_duty_pct = 25u;
        return 2;
    }
    if (z->emergency && temp_c10 <= z->trip_crit_c10 - z->hyst_c10) z->emergency = 0u;
    if (temp_c10 >= z->trip_warn_c10) {
        z->throttled = 1u; z->accel_duty_pct = 50u;
        return 1;
    }
    if (z->throttled && temp_c10 <= z->trip_warn_c10 - z->hyst_c10) {
        z->throttled = 0u; z->accel_duty_pct = 100u;
    }
    return 0;
}

/* ---- §34 eFuse ---- */
int efuse_check_provision(const struct dyad_efuse_field *f, bool want_write)
{
    if (!f || f->bit_len == 0u) return -EINVAL;
    if (want_write && f->read_only) return -EROFS;
    return 0;
}

bool efuse_fw_compat(uint16_t fw_min_rev, uint16_t chip_rev)
{
    return chip_rev >= fw_min_rev;
}
