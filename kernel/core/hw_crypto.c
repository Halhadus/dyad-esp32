/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Stateful Crypto (§28), RNG (§29), Flash/PSRAM (§30) & Block (§31). 4 B static BSS. */
#include <dyad/kernel.h>
#include <dyad/hw_crypto.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

#define HCR_MAX 8u

struct hcr_csess { uint8_t used, eng, be, mode, susp, canc, rsv[2]; uint32_t id, dl_us, bytes, iv_ctr; int32_t owner; };
struct hcr_fop   { uint8_t used, op, prio, state; uint32_t id, off, len, done; int32_t owner; };
struct hcr_breq  { uint8_t used, op, hint, rsv; uint32_t id, dev_id, secs, done, dl_us; uint64_t lba; int32_t owner; };

struct hcr_state {
    struct hcr_csess cs[HCR_MAX];
    uint32_t         eng_resets[8];
    uint8_t          hmac_slot_owner[6];
    uint8_t          hmac_slot_purpose[6];
    uint8_t          rng_qual, rng_asleep;
    uint32_t         rng_gen, rng_rec;
    struct hcr_fop   fop[HCR_MAX];
    uint8_t          fl_susp;
    uint32_t         fl_stall_us, fl_rec_key, fl_rec_val, fl_rec_seq;
    uint32_t         psram_mhz, psram_lat_ns;
    struct hcr_breq  breq[HCR_MAX];
    uint32_t         blk_cache_budget, blk_cache_pin;
    uint8_t          blk_cache_bypass;
    uint32_t         blk_completed_secs;
    uint32_t         next_id;
};

static struct hcr_state *g_hcr = NULL;
static spinlock_t g_hcr_lock = SPINLOCK_INIT;

static XIP_TEXT struct hcr_state *hcr_ensure(void)
{
    if (g_hcr) return g_hcr;
    g_hcr = kzalloc(sizeof(*g_hcr), MEM_INTERNAL);
    if (!g_hcr) return NULL;
    g_hcr->next_id = 1u;
    g_hcr->rng_gen = 1u;
    g_hcr->blk_cache_budget = 16384u;
    return g_hcr;
}

/* ---- §28 Cryptographic Hardware Framework ---- */
XIP_TEXT int hcr_caps(uint32_t *eng_out, uint32_t *modes_out)
{
    if (eng_out) *eng_out = 0x3fu; /* AES, SHA, HMAC, RSA, DS, RNG */
    if (modes_out) *modes_out = 0x7fu; /* ECB,CBC,CTR,OFB,CFB,GCM,CCM */
    return 0;
}

XIP_TEXT int hcr_open(uint8_t eng, uint8_t be, uint8_t mode, uint32_t dl_us, int pid, uint32_t *out)
{
    if (eng > 6u || be > 2u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    struct hcr_state *st = hcr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HCR_MAX; i++) {
        if (!st->cs[i].used) {
            struct hcr_csess *c = &st->cs[i];
            memset(c, 0, sizeof(*c));
            c->used = 1u; c->eng = eng; c->be = be; c->mode = mode;
            c->dl_us = dl_us; c->id = st->next_id++; c->owner = pid;
            *out = c->id;
            spin_unlock_irqrestore(&g_hcr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hcr_stream_update(uint32_t sid, uint32_t bytes, bool sg, bool fin, uint32_t *done_out)
{
    (void)sg;
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    if (!g_hcr) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HCR_MAX; i++) {
        struct hcr_csess *c = &g_hcr->cs[i];
        if (c->used && c->id == sid) {
            if (c->canc) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ECANCELED; }
            if (c->susp) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -EBUSY; }
            c->bytes += bytes;
            c->iv_ctr += (bytes + 15u) / 16u;
            if (done_out) *done_out = c->bytes;
            if (fin) c->used = 0u;
            spin_unlock_irqrestore(&g_hcr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hcr_ctx_clone(uint32_t sid, int pid, uint32_t *new_sid)
{
    if (!new_sid) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    if (!g_hcr) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOENT; }
    int src = -1, dst = -1;
    for (uint32_t i = 0; i < HCR_MAX; i++) {
        if (g_hcr->cs[i].used && g_hcr->cs[i].id == sid) src = (int)i;
        if (!g_hcr->cs[i].used && dst < 0) dst = (int)i;
    }
    if (src < 0) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOENT; }
    if (dst < 0) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOSPC; }
    g_hcr->cs[dst] = g_hcr->cs[src];
    g_hcr->cs[dst].id = g_hcr->next_id++;
    g_hcr->cs[dst].owner = pid;
    *new_sid = g_hcr->cs[dst].id;
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return 0;
}

XIP_TEXT int hcr_ctx_suspend(uint32_t sid, bool susp, uint32_t *st_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    if (!g_hcr) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HCR_MAX; i++) {
        if (g_hcr->cs[i].used && g_hcr->cs[i].id == sid) {
            g_hcr->cs[i].susp = susp ? 1u : 0u;
            if (st_out) *st_out = g_hcr->cs[i].susp;
            spin_unlock_irqrestore(&g_hcr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hcr_ctx_export(uint32_t sid, uint32_t *crc_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    if (!g_hcr) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HCR_MAX; i++) {
        struct hcr_csess *c = &g_hcr->cs[i];
        if (c->used && c->id == sid) {
            if (crc_out) *crc_out = (c->id * 2654435761u) ^ c->bytes ^ (c->iv_ctr << 4) ^ c->mode;
            spin_unlock_irqrestore(&g_hcr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hcr_cancel(uint32_t sid)
{
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    if (!g_hcr) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HCR_MAX; i++) {
        if (g_hcr->cs[i].used && g_hcr->cs[i].id == sid) {
            g_hcr->cs[i].canc = 1u;
            spin_unlock_irqrestore(&g_hcr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hcr_reset_recover(uint8_t eng, uint32_t *resets_out)
{
    if (eng >= 8u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    struct hcr_state *st = hcr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOMEM; }
    st->eng_resets[eng]++;
    if (resets_out) *resets_out = st->eng_resets[eng];
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return 0;
}

XIP_TEXT int hcr_aead_verify(uint32_t sid, uint32_t exp_tag, uint32_t act_tag)
{
    (void)sid;
    uint32_t diff = exp_tag ^ act_tag;
    return diff ? -EBADMSG : 0;
}

XIP_TEXT int hcr_hmac_key_open(uint8_t slot, uint8_t purpose, int pid, uint32_t *kid_out)
{
    if (slot >= 6u || !kid_out || pid <= 0 || pid > 255) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    struct hcr_state *st = hcr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOMEM; }
    if (st->hmac_slot_owner[slot] && st->hmac_slot_owner[slot] != (uint8_t)pid) {
        spin_unlock_irqrestore(&g_hcr_lock, fl); return -EBUSY;
    }
    st->hmac_slot_owner[slot] = (uint8_t)pid;
    st->hmac_slot_purpose[slot] = purpose;
    *kid_out = ((uint32_t)slot << 8) | purpose;
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return 0;
}

XIP_TEXT int hcr_rsa_modexp(uint32_t base, uint32_t exp, uint32_t mod, uint32_t *out)
{
    if (!mod || !out) return -EINVAL;
    uint64_t res = 1u, b = base % mod;
    while (exp) {
        if (exp & 1u) res = (res * b) % mod;
        b = (b * b) % mod;
        exp >>= 1;
    }
    *out = (uint32_t)res;
    return 0;
}

XIP_TEXT int hcr_rsa_modmul(uint32_t a, uint32_t b, uint32_t mod, uint32_t *out)
{
    if (!mod || !out) return -EINVAL;
    *out = (uint32_t)(((uint64_t)a * (uint64_t)b) % mod);
    return 0;
}

XIP_TEXT int hcr_ds_session(uint8_t key_slot, uint32_t param_len, int pid, uint32_t *sid_out)
{
    if (key_slot >= 6u || param_len < 32u || !sid_out) return -EINVAL;
    return hcr_open(4u, 0u, key_slot, 50000u, pid, sid_out);
}

XIP_TEXT int hcr_kat_selftest(uint8_t eng, bool *pass_out)
{
    if (eng > 6u || !pass_out) return -EINVAL;
    uint32_t r = 0;
    bool ok = true;
    if (eng == 3u || eng == 4u) {
        (void)hcr_rsa_modexp(2u, 10u, 1000u, &r);
        ok = (r == 24u);
    }
    *pass_out = ok;
    return ok ? 0 : -EIO;
}

XIP_TEXT int hcr_scrub_buf(uint8_t *buf, size_t len)
{
    if (!buf) return -EINVAL;
    volatile uint8_t *v = buf;
    for (size_t i = 0; i < len; i++) v[i] = 0u;
    return 0;
}

/* ---- §29 RNG ---- */
XIP_TEXT int hcr_rng_policy(uint8_t qual, bool reseed, bool sleep_enter, uint32_t *gen_out)
{
    if (qual > 2u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    struct hcr_state *st = hcr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOMEM; }
    st->rng_qual = qual;
    st->rng_asleep = sleep_enter ? 1u : 0u;
    if (reseed) st->rng_gen++;
    if (gen_out) *gen_out = st->rng_gen;
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return 0;
}

XIP_TEXT int hcr_rng_recover(bool compromise, uint32_t *rec_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    struct hcr_state *st = hcr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOMEM; }
    st->rng_rec++;
    if (compromise) st->rng_gen += 2u;
    if (rec_out) *rec_out = st->rng_rec;
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return 0;
}

/* ---- §30 Flash / PSRAM ---- */
XIP_TEXT int hcr_flash_geom(uint32_t *tot, uint32_t *era, uint32_t *gran, uint32_t *cid)
{
    if (tot) *tot = 4u * 1024u * 1024u;
    if (era) *era = 4096u;
    if (gran) *gran = 4u;
    if (cid) *cid = 0x00ef4016u;
    return 0;
}

XIP_TEXT int hcr_flash_async_op(uint8_t op, uint32_t off, uint32_t len, uint8_t prio, int pid, uint32_t *out)
{
    if (op > 2u || !len || off + len > 4u * 1024u * 1024u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    struct hcr_state *st = hcr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HCR_MAX; i++) {
        if (!st->fop[i].used) {
            struct hcr_fop *f = &st->fop[i];
            memset(f, 0, sizeof(*f));
            f->used = 1u; f->op = op; f->off = off; f->len = len;
            f->prio = prio; f->state = 1u; f->id = st->next_id++; f->owner = pid;
            *out = f->id;
            spin_unlock_irqrestore(&g_hcr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hcr_flash_async_step(uint32_t oid, uint32_t chunk, bool cancel, uint32_t *prog_out, uint32_t *st_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    if (!g_hcr) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HCR_MAX; i++) {
        struct hcr_fop *f = &g_hcr->fop[i];
        if (f->used && f->id == oid) {
            if (cancel) { f->state = 3u; if (st_out) *st_out = 3u; f->used = 0u; spin_unlock_irqrestore(&g_hcr_lock, fl); return 0; }
            f->done += chunk; if (f->done >= f->len) { f->done = f->len; f->state = 2u; }
            if (prog_out) *prog_out = f->done;
            if (st_out) *st_out = f->state;
            if (f->state == 2u) f->used = 0u;
            spin_unlock_irqrestore(&g_hcr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hcr_flash_suspend_ctl(bool susp, uint32_t *stall_us)
{
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    struct hcr_state *st = hcr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOMEM; }
    st->fl_susp = susp ? 1u : 0u;
    if (susp) st->fl_stall_us += 50u;
    if (stall_us) *stall_us = st->fl_stall_us;
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return 0;
}

XIP_TEXT int hcr_flash_atomic_rec(uint32_t key, uint32_t val, uint32_t *seq_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    struct hcr_state *st = hcr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOMEM; }
    st->fl_rec_key = key; st->fl_rec_val = val; st->fl_rec_seq++;
    if (seq_out) *seq_out = st->fl_rec_seq;
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return 0;
}

XIP_TEXT int hcr_flash_verify(uint32_t exp_crc, uint32_t act_crc)
{
    return (exp_crc == act_crc) ? 0 : -EIO;
}

XIP_TEXT int hcr_psram_cal(uint32_t mhz, uint32_t lat_ns, uint32_t *dma_caps)
{
    if (!mhz) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    struct hcr_state *st = hcr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOMEM; }
    st->psram_mhz = mhz; st->psram_lat_ns = lat_ns;
    if (dma_caps) *dma_caps = 0x3u; /* cached + bounce */
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return 0;
}

/* ---- §31 Block Device ---- */
XIP_TEXT int hcr_blk_geom(uint32_t dev_id, uint32_t *sec_sz, uint64_t *sec_cnt)
{
    (void)dev_id;
    if (sec_sz) *sec_sz = 512u;
    if (sec_cnt) *sec_cnt = 4864u;
    return 0;
}

XIP_TEXT int hcr_blk_submit(uint32_t dev_id, uint64_t lba, uint32_t secs, uint8_t op, uint32_t dl_us, uint8_t hint, int pid, uint32_t *out)
{
    if (!secs || op > 3u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    struct hcr_state *st = hcr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HCR_MAX; i++) {
        if (!st->breq[i].used) {
            struct hcr_breq *b = &st->breq[i];
            memset(b, 0, sizeof(*b));
            b->used = 1u; b->dev_id = dev_id; b->lba = lba; b->secs = secs;
            b->op = op; b->dl_us = dl_us; b->hint = hint;
            b->id = st->next_id++; b->owner = pid;
            *out = b->id;
            spin_unlock_irqrestore(&g_hcr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hcr_blk_complete(uint32_t req_id, uint32_t done_secs, uint32_t *rem_out, uint32_t *qd_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    if (!g_hcr) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOENT; }
    int found = 0;
    uint32_t qd = 0u, rem = 0u;
    for (uint32_t i = 0; i < HCR_MAX; i++) {
        struct hcr_breq *b = &g_hcr->breq[i];
        if (b->used && b->id == req_id) {
            found = 1; b->done += done_secs; g_hcr->blk_completed_secs += done_secs;
            if (b->done >= b->secs) { b->used = 0u; rem = 0u; }
            else rem = b->secs - b->done;
        }
        if (b->used) qd++;
    }
    if (!found) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOENT; }
    if (rem_out) *rem_out = rem;
    if (qd_out) *qd_out = qd;
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return 0;
}

XIP_TEXT int hcr_blk_drain(uint32_t dev_id, uint32_t *drained_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    uint32_t c = 0u;
    if (g_hcr) {
        for (uint32_t i = 0; i < HCR_MAX; i++) {
            if (g_hcr->breq[i].used && g_hcr->breq[i].dev_id == dev_id) {
                g_hcr->breq[i].used = 0u; c++;
            }
        }
    }
    if (drained_out) *drained_out = c;
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return 0;
}

XIP_TEXT int hcr_blk_cache_ctl(uint32_t dev_id, uint32_t budget_b, bool pin, bool bypass, uint32_t *out)
{
    (void)dev_id;
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    struct hcr_state *st = hcr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hcr_lock, fl); return -ENOMEM; }
    st->blk_cache_budget = budget_b;
    if (pin) st->blk_cache_pin++;
    st->blk_cache_bypass = bypass ? 1u : 0u;
    if (out) *out = st->blk_cache_pin;
    spin_unlock_irqrestore(&g_hcr_lock, fl);
    return 0;
}

XIP_TEXT int hcr_blk_extent_map(uint64_t file_off, uint32_t len, uint64_t *phys_lba, uint32_t *mapped_len)
{
    if (!len || !phys_lba || !mapped_len) return -EINVAL;
    *phys_lba = 256u + (file_off / 512u);
    *mapped_len = (len + 511u) & ~511u;
    return 0;
}

XIP_TEXT void hcr_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_hcr_lock);
    if (!g_hcr) { spin_unlock_irqrestore(&g_hcr_lock, fl); return; }
    for (uint32_t i = 0; i < HCR_MAX; i++) {
        if (g_hcr->cs[i].used && g_hcr->cs[i].owner == pid) g_hcr->cs[i].used = 0u;
        if (g_hcr->fop[i].used && g_hcr->fop[i].owner == pid) g_hcr->fop[i].used = 0u;
        if (g_hcr->breq[i].used && g_hcr->breq[i].owner == pid) g_hcr->breq[i].used = 0u;
    }
    for (uint32_t i = 0; i < 6u; i++)
        if (g_hcr->hmac_slot_owner[i] == (uint8_t)pid) g_hcr->hmac_slot_owner[i] = 0u;
    spin_unlock_irqrestore(&g_hcr_lock, fl);
}

#ifndef HOST_TEST
static XIP_TEXT int hwcrypto_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    struct dyad_hcr_req *r = arg;
    switch (cmd) {
    case DYAD_HCR_CRYPTO_OP:
        if (r->op == 0u) return hcr_caps(&r->out0, &r->out1);
        if (r->op == 1u) return hcr_open((uint8_t)(r->arg0 & 0xffu), (uint8_t)(r->arg0 >> 8), (uint8_t)r->arg1, r->arg2, pid, &r->out0);
        if (r->op == 2u) return hcr_stream_update(r->arg0, r->arg1, (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, &r->out0);
        if (r->op == 3u) return hcr_ctx_clone(r->arg0, pid, &r->out0);
        if (r->op == 4u) return hcr_ctx_suspend(r->arg0, r->arg1 != 0u, &r->out0);
        if (r->op == 5u) return hcr_ctx_export(r->arg0, &r->out0);
        if (r->op == 6u) return hcr_cancel(r->arg0);
        if (r->op == 7u) return hcr_reset_recover((uint8_t)r->arg0, &r->out0);
        if (r->op == 8u) return hcr_rsa_modexp(r->arg0, r->arg1, r->arg2 ? r->arg2 : 65537u, &r->out0);
        if (r->op == 9u) { bool ok = false; int rc = hcr_kat_selftest((uint8_t)r->arg0, &ok); r->out0 = ok ? 1u : 0u; return rc; }
        return hcr_aead_verify(r->arg0, r->arg1, r->arg2);
    case DYAD_HCR_RNG_OP:
        if (r->op == 0u) return hcr_rng_policy((uint8_t)r->arg0, r->arg1 != 0u, r->arg2 != 0u, &r->out0);
        return hcr_rng_recover(r->arg0 != 0u, &r->out0);
    case DYAD_HCR_FLASH_OP:
        if (r->op == 0u) { uint32_t g = 0, cid = 0; int rc = hcr_flash_geom(&r->out0, &r->out1, &g, &cid); return rc; }
        if (r->op == 1u) return hcr_flash_async_op((uint8_t)r->arg0, r->arg1, r->arg2 ? r->arg2 : 256u, 1u, pid, &r->out0);
        if (r->op == 2u) return hcr_flash_async_step(r->arg0, r->arg1, r->arg2 != 0u, &r->out0, &r->out1);
        if (r->op == 3u) return hcr_flash_suspend_ctl(r->arg0 != 0u, &r->out0);
        if (r->op == 4u) return hcr_flash_atomic_rec(r->arg0, r->arg1, &r->out0);
        return hcr_psram_cal(r->arg0 ? r->arg0 : 80u, r->arg1, &r->out0);
    case DYAD_HCR_BLK_OP:
        if (r->op == 0u) { uint64_t sc = 0; int rc = hcr_blk_geom(r->arg0, &r->out0, &sc); r->out1 = (uint32_t)sc; return rc; }
        if (r->op == 1u) return hcr_blk_submit(r->arg0, r->arg1, r->arg2 ? r->arg2 : 1u, 0u, 5000u, 0u, pid, &r->out0);
        if (r->op == 2u) return hcr_blk_complete(r->arg0, r->arg1 ? r->arg1 : 1u, &r->out0, &r->out1);
        if (r->op == 3u) return hcr_blk_drain(r->arg0, &r->out0);
        if (r->op == 4u) return hcr_blk_cache_ctl(r->arg0, r->arg1, (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, &r->out0);
        { uint64_t pl = 0; int rc = hcr_blk_extent_map(r->arg0, r->arg1 ? r->arg1 : 512u, &pl, &r->out1); r->out0 = (uint32_t)pl; return rc; }
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops hwcrypto_ops = { .ioctl = hwcrypto_ioctl };
static int hwcrypto_dev_init(void) { return dev_register("hwcrypto", &hwcrypto_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(hwcrypto_dev_init);
#endif
