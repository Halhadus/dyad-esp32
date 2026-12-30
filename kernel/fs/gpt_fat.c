/* SPDX-License-Identifier: GPL-3.0-or-later */
/* GPT partition table parser, FAT32 BPB parser, USB MSC BOT/SCSI helpers, and storage hotplug registry. */
#include <dyad/kernel.h>
#include <dyad/gpt_fat.h>
#include <dyad/block.h>

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32); }

int blk_probe_gpt(int blk_id, struct gpt_part *out, int max_parts)
{
    if (!out || max_parts <= 0) return -EINVAL;
    uint32_t block_size, blocks, generation;
    int r = blk_media_info(blk_id, &block_size, &blocks, &generation);
    if (r < 0) return r;
    if (block_size != 512u) return -EOPNOTSUPP;
    uint8_t hdr[512];
    r = blk_read_generation(blk_id, generation, 1u, 1u, hdr);
    if (r < 0) return r;
    if (memcmp(hdr, "EFI PART", 8u) != 0) return -ENODATA;
    uint64_t part_lba64 = le64(hdr + 72);
    uint32_t num_ent    = le32(hdr + 80);
    uint32_t ent_sz     = le32(hdr + 84);
    if (part_lba64 < 2u || part_lba64 >= blocks || ent_sz < 128u || ent_sz > 512u ||
        (ent_sz & (ent_sz - 1u)) || num_ent == 0) return -EBADMSG;
    uint32_t part_lba = (uint32_t)part_lba64;
    uint32_t per_sec = 512u / ent_sz;
    if (1u + (num_ent - 1u) / per_sec > blocks - part_lba) return -EBADMSG;
    if (num_ent > 1024u) num_ent = 1024u;
    int found = 0;
    uint8_t sec[512];
    for (uint32_t i = 0; i < num_ent && found < max_parts; i++) {
        if ((i % per_sec) == 0) {
            r = blk_read_generation(blk_id, generation, part_lba + i / per_sec, 1u, sec);
            if (r < 0) return r;
        }
        const uint8_t *e = sec + (i % per_sec) * ent_sz;
        bool zero = true;
        for (int k = 0; k < 16; k++) if (e[k] != 0) { zero = false; break; }
        if (zero) continue;
        uint64_t first_lba = le64(e + 32), last_lba = le64(e + 40);
        if (first_lba > last_lba || last_lba >= blocks) return -EBADMSG;
        memcpy(out[found].type_guid, e, 16u);
        out[found].first_lba = first_lba;
        out[found].last_lba  = last_lba;
        out[found].active = 1u;
        found++;
    }
    return found;
}

int fat32_parse_bpb(const uint8_t sec0[512], struct fat32_info *out)
{
    if (!sec0 || !out) return -EINVAL;
    if (sec0[510] != 0x55u || sec0[511] != 0xaau) return -ENODATA;
    uint16_t bps = le16(sec0 + 11);
    uint8_t spc = sec0[13];
    uint16_t rsvd = le16(sec0 + 14);
    uint8_t nfats = sec0[16];
    uint16_t root_ents = le16(sec0 + 17);
    uint32_t fatsz = le32(sec0 + 36);
    uint32_t root = le32(sec0 + 44);
    if (bps != 512u || spc == 0 || (spc & (spc - 1u)) != 0u ||
        rsvd == 0u || nfats == 0 || root_ents != 0u || fatsz == 0 || root < 2u) return -EINVAL;
    uint64_t fdata = (uint64_t)rsvd + (uint64_t)nfats * (uint64_t)fatsz;
    if (fdata == 0u || fdata > UINT32_MAX) return -EBADMSG;
    out->bytes_per_sec = bps;
    out->sec_per_clus = spc;
    out->rsvd_secs = rsvd;
    out->num_fats = nfats;
    out->fat_size = fatsz;
    out->root_clus = root;
    out->first_data_sec = (uint32_t)fdata;
    return 0;
}

int msc_build_cbw(uint8_t out[31], const struct msc_cbw *cbw)
{
    if (!out || !cbw || cbw->cb_len == 0 || cbw->cb_len > 16u) return -EINVAL;
    memset(out, 0, 31u);
    out[0] = 0x55; out[1] = 0x53; out[2] = 0x42; out[3] = 0x43; /* "USBC" */
    memcpy(out + 4, &cbw->tag, 4u);
    memcpy(out + 8, &cbw->data_len, 4u);
    out[12] = cbw->flags;
    out[13] = cbw->lun & 0x0fu;
    out[14] = cbw->cb_len;
    memcpy(out + 15, cbw->cb, cbw->cb_len);
    return 31;
}

int msc_parse_csw(const uint8_t in[13], uint32_t expect_tag, uint32_t *residue, uint8_t *status)
{
    if (!in) return -EINVAL;
    if (in[0] != 0x55 || in[1] != 0x53 || in[2] != 0x42 || in[3] != 0x53) return -EBADMSG;
    uint32_t tag = le32(in + 4);
    if (tag != expect_tag) return -EIO;
    if (residue) *residue = le32(in + 8);
    if (status) *status = in[12];
    return in[12] == 0 ? 0 : -EIO;
}

void msc_cdb_read10(uint8_t cdb[10], uint32_t lba, uint16_t blocks)
{
    memset(cdb, 0, 10u);
    cdb[0] = 0x28u;
    cdb[2] = (uint8_t)(lba >> 24); cdb[3] = (uint8_t)(lba >> 16);
    cdb[4] = (uint8_t)(lba >> 8);  cdb[5] = (uint8_t)lba;
    cdb[7] = (uint8_t)(blocks >> 8); cdb[8] = (uint8_t)blocks;
}

void msc_cdb_write10(uint8_t cdb[10], uint32_t lba, uint16_t blocks)
{
    memset(cdb, 0, 10u);
    cdb[0] = 0x2au;
    cdb[2] = (uint8_t)(lba >> 24); cdb[3] = (uint8_t)(lba >> 16);
    cdb[4] = (uint8_t)(lba >> 8);  cdb[5] = (uint8_t)lba;
    cdb[7] = (uint8_t)(blocks >> 8); cdb[8] = (uint8_t)blocks;
}

void msc_cdb_test_unit_ready(uint8_t cdb[6])
{
    memset(cdb, 0, 6u);
    cdb[0] = 0x00u;
}

void msc_cdb_read_cap10(uint8_t cdb[10])
{
    memset(cdb, 0, 10u);
    cdb[0] = 0x25u;
}

void msc_cdb_read_cap16(uint8_t cdb[16])
{
    memset(cdb, 0, 16u);
    cdb[0] = 0x9eu; /* SERVICE ACTION IN(16) */
    cdb[1] = 0x10u; /* READ CAPACITY(16) */
    cdb[13] = 32u;  /* allocation length */
}

void msc_cdb_request_sense(uint8_t cdb[6], uint8_t alloc_len)
{
    memset(cdb, 0, 6u);
    cdb[0] = 0x03u;
    cdb[4] = alloc_len;
}

#include <dyad/sync.h>

#define HP_MAX 4
static struct { storage_hp_cb_t cb; void *arg; uint8_t used; } g_hp[HP_MAX];
static spinlock_t g_hp_lock = SPINLOCK_INIT;

int storage_hp_subscribe(storage_hp_cb_t cb, void *arg)
{
    if (!cb) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_hp_lock);
    for (int i = 0; i < HP_MAX; i++) {
        if (!g_hp[i].used) {
            g_hp[i].used = 1;
            g_hp[i].cb = cb;
            g_hp[i].arg = arg;
            spin_unlock_irqrestore(&g_hp_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_hp_lock, f);
    return -ENOSPC;
}

void storage_notify_hotplug(int blk_id, bool inserted)
{
    storage_hp_cb_t cbs[HP_MAX];
    void *args[HP_MAX];
    int n = 0;
    uint32_t f = spin_lock_irqsave(&g_hp_lock);
    for (int i = 0; i < HP_MAX; i++) {
        if (g_hp[i].used && g_hp[i].cb) {
            cbs[n] = g_hp[i].cb;
            args[n] = g_hp[i].arg;
            n++;
        }
    }
    spin_unlock_irqrestore(&g_hp_lock, f);
    for (int i = 0; i < n; i++) cbs[i](blk_id, inserted, args[i]);
}

#ifndef HOST_TEST
extern int usb_host_bulk_xfer(int ch, uint8_t addr, uint8_t ep, bool in_dir,
                              uint16_t mps, uint8_t *toggle, void *buf, uint16_t len, uint16_t *actual_out);
#endif

struct usb_msc_priv {
    struct usb_msc_cfg cfg;
    int      blk_id;
    uint8_t  tog_in;
    uint8_t  tog_out;
    uint16_t mps_in;
    uint16_t mps_out;
    uint32_t next_tag;
    bool     used;
    bool     detached;
    struct mutex lock;
};

static struct usb_msc_priv g_msc_devs[2];

int usb_msc_probe_capacity(int ch, uint8_t addr, uint8_t ep_in, uint8_t ep_out,
                           uint8_t lun, uint16_t mps_in, uint16_t mps_out,
                           uint8_t *tog_in_io, uint8_t *tog_out_io,
                           uint32_t *num_blocks_out, uint32_t *block_size_out)
{
#ifdef HOST_TEST
    (void)ch; (void)addr; (void)ep_in; (void)ep_out; (void)lun; (void)mps_in; (void)mps_out;
    (void)tog_in_io; (void)tog_out_io; (void)num_blocks_out; (void)block_size_out;
    return -ENODEV;
#else
    if (mps_in == 0u || mps_out == 0u) return -EINVAL;
    uint8_t tog_in = tog_in_io ? *tog_in_io : 0u;
    uint8_t tog_out = tog_out_io ? *tog_out_io : 0u;
    uint32_t tag = 1u;
    uint8_t cbw_buf[32] __aligned(4);
    uint8_t csw_buf[16] __aligned(4);
    uint8_t cap[8] __aligned(4);
    uint8_t sense[18] __aligned(4);
    struct msc_cbw cbw;
    int rc = 0;

    /* TEST UNIT READY with bounded retry + REQUEST SENSE on non-zero status */
    bool ready = false;
    for (int tries = 0; tries < 3; tries++) {
        memset(&cbw, 0, sizeof(cbw));
        cbw.tag = tag++;
        cbw.lun = lun;
        cbw.cb_len = 6u;
        msc_cdb_test_unit_ready(cbw.cb);
        if (msc_build_cbw(cbw_buf, &cbw) != 31) { rc = -EINVAL; goto out; }
        uint16_t cbw_got = 0, csw_got = 0;
        int r = usb_host_bulk_xfer(ch, addr, ep_out, false, mps_out, &tog_out, cbw_buf, 31u, &cbw_got);
        if (r < 0 || cbw_got != 31u) { rc = (r < 0) ? r : -EIO; goto out; }
        r = usb_host_bulk_xfer(ch, addr, ep_in, true, mps_in, &tog_in, csw_buf, 13u, &csw_got);
        if (r < 0 || csw_got != 13u) { rc = -EIO; goto out; }
        uint32_t res = 0; uint8_t st = 0;
        if (msc_parse_csw(csw_buf, cbw.tag, &res, &st) == 0) { ready = true; break; }
        /* Issue REQUEST SENSE to clear UNIT ATTENTION / inspect readiness */
        memset(&cbw, 0, sizeof(cbw));
        cbw.tag = tag++;
        cbw.data_len = 18u;
        cbw.flags = 0x80u;
        cbw.lun = lun;
        cbw.cb_len = 6u;
        msc_cdb_request_sense(cbw.cb, 18u);
        if (msc_build_cbw(cbw_buf, &cbw) == 31) {
            uint16_t sg = 0;
            if (usb_host_bulk_xfer(ch, addr, ep_out, false, mps_out, &tog_out, cbw_buf, 31u, &cbw_got) == 0 &&
                cbw_got == 31u) {
                (void)usb_host_bulk_xfer(ch, addr, ep_in, true, mps_in, &tog_in, sense, 18u, &sg);
                (void)usb_host_bulk_xfer(ch, addr, ep_in, true, mps_in, &tog_in, csw_buf, 13u, &csw_got);
            }
        }
    }
    if (!ready) { rc = -EAGAIN; goto out; }

    /* READ CAPACITY(10) */
    memset(&cbw, 0, sizeof(cbw));
    cbw.tag = tag++;
    cbw.data_len = 8u;
    cbw.flags = 0x80u;
    cbw.lun = lun;
    cbw.cb_len = 10u;
    msc_cdb_read_cap10(cbw.cb);
    if (msc_build_cbw(cbw_buf, &cbw) != 31) { rc = -EINVAL; goto out; }
    uint16_t cbw_got = 0, got = 0, csw_got = 0;
    int r = usb_host_bulk_xfer(ch, addr, ep_out, false, mps_out, &tog_out, cbw_buf, 31u, &cbw_got);
    if (r < 0 || cbw_got != 31u) { rc = (r < 0) ? r : -EIO; goto out; }
    r = usb_host_bulk_xfer(ch, addr, ep_in, true, mps_in, &tog_in, cap, 8u, &got);
    if (r < 0 || got != 8u) { rc = -EIO; goto out; }
    r = usb_host_bulk_xfer(ch, addr, ep_in, true, mps_in, &tog_in, csw_buf, 13u, &csw_got);
    if (r < 0 || csw_got != 13u) { rc = -EIO; goto out; }
    uint32_t res = 0; uint8_t st = 0;
    if (msc_parse_csw(csw_buf, cbw.tag, &res, &st) < 0 || res != 0u) { rc = -EIO; goto out; }

    uint32_t last_lba = ((uint32_t)cap[0] << 24) | ((uint32_t)cap[1] << 16) |
                        ((uint32_t)cap[2] << 8)  | (uint32_t)cap[3];
    uint32_t blk_sz   = ((uint32_t)cap[4] << 24) | ((uint32_t)cap[5] << 16) |
                        ((uint32_t)cap[6] << 8)  | (uint32_t)cap[7];
    if (last_lba == UINT32_MAX) { rc = -EOVERFLOW; goto out; } /* requires >2 TiB READ CAPACITY(16) */
    if (blk_sz == 0u || (blk_sz & (blk_sz - 1u)) != 0u || blk_sz < 512u || blk_sz > 4096u) {
        rc = -EBADMSG;
        goto out;
    }
    if (num_blocks_out) *num_blocks_out = last_lba + 1u;
    if (block_size_out) *block_size_out = blk_sz;
out:
    /* Always hand back updated DATA toggle state, even on error paths */
    if (tog_in_io) *tog_in_io = tog_in;
    if (tog_out_io) *tog_out_io = tog_out;
    return rc;
#endif
}

static int usb_msc_rw(void *priv, uint32_t lba, uint32_t count, void *buf, bool write)
{
#ifdef HOST_TEST
    (void)priv; (void)lba; (void)count; (void)buf; (void)write;
    return -ENODEV;
#else
    struct usb_msc_priv *m = priv;
    if (!m || !buf || count == 0u) return -EINVAL;
    if (count > 0xffffu || m->cfg.block_size == 0u) return -EINVAL;
    uint64_t bytes64 = (uint64_t)count * (uint64_t)m->cfg.block_size;
    if (bytes64 == 0u || bytes64 > 0xffffu) return -E2BIG;
    uint32_t bytes = (uint32_t)bytes64;

    mutex_lock(&m->lock);
    if (!m->used || m->detached) {
        mutex_unlock(&m->lock);
        return -ENODEV;
    }
    struct msc_cbw cbw;
    memset(&cbw, 0, sizeof(cbw));
    cbw.tag = ++m->next_tag;
    cbw.data_len = bytes;
    cbw.flags = write ? 0x00u : 0x80u;
    cbw.lun = m->cfg.lun;
    cbw.cb_len = 10u;
    if (write) msc_cdb_write10(cbw.cb, lba, (uint16_t)count);
    else       msc_cdb_read10(cbw.cb, lba, (uint16_t)count);

    uint8_t cbw_buf[32] __aligned(4);
    uint8_t csw_buf[16] __aligned(4);
    int r = msc_build_cbw(cbw_buf, &cbw);
    if (r != 31) { mutex_unlock(&m->lock); return (r < 0) ? r : -EINVAL; }
    uint16_t cbw_actual = 0;
    r = usb_host_bulk_xfer(m->cfg.ch, m->cfg.addr, m->cfg.ep_out, false,
                           m->mps_out, &m->tog_out, cbw_buf, 31u, &cbw_actual);
    if (r < 0 || cbw_actual != 31u) {
        mutex_unlock(&m->lock);
        return (r < 0) ? r : -EIO;
    }
    uint16_t data_actual = 0;
    if (write)
        r = usb_host_bulk_xfer(m->cfg.ch, m->cfg.addr, m->cfg.ep_out, false,
                               m->mps_out, &m->tog_out, buf, (uint16_t)bytes, &data_actual);
    else
        r = usb_host_bulk_xfer(m->cfg.ch, m->cfg.addr, m->cfg.ep_in, true,
                               m->mps_in, &m->tog_in, buf, (uint16_t)bytes, &data_actual);
    uint16_t csw_actual = 0;
    int cr = usb_host_bulk_xfer(m->cfg.ch, m->cfg.addr, m->cfg.ep_in, true,
                                m->mps_in, &m->tog_in, csw_buf, 13u, &csw_actual);
    mutex_unlock(&m->lock);
    if (r < 0) return r;
    if (cr < 0 || csw_actual != 13u) return -EIO;
    uint32_t residue = 0;
    uint8_t st = 0;
    r = msc_parse_csw(csw_buf, cbw.tag, &residue, &st);
    if (r < 0) return r;
    if (data_actual != bytes || residue != 0u) return -EIO;
    return 0;
#endif
}

static int usb_msc_read(void *priv, uint32_t lba, uint32_t count, void *buf)
{
    return usb_msc_rw(priv, lba, count, buf, false);
}

static int usb_msc_write(void *priv, uint32_t lba, uint32_t count, const void *buf)
{
    return usb_msc_rw(priv, lba, count, (void *)(uintptr_t)buf, true);
}

static const struct blk_ops usb_msc_blk_ops = {
    .read_blocks = usb_msc_read,
    .write_blocks = usb_msc_write,
};

int usb_msc_register_blk(const struct usb_msc_cfg *cfg)
{
    uint16_t mi = (cfg && cfg->mps_in) ? cfg->mps_in : (cfg ? cfg->mps : 0u);
    uint16_t mo = (cfg && cfg->mps_out) ? cfg->mps_out : (cfg ? cfg->mps : 0u);
    if (!cfg || cfg->block_size == 0u || cfg->num_blocks == 0u || mi == 0u || mo == 0u) return -EINVAL;
    int slot = -1;
    for (int i = 0; i < 2; i++) if (!g_msc_devs[i].used) { slot = i; break; }
    if (slot < 0) return -ENOSPC;
    g_msc_devs[slot].cfg = *cfg;
    g_msc_devs[slot].blk_id = -1;
    g_msc_devs[slot].tog_in = cfg->tog_in;
    g_msc_devs[slot].tog_out = cfg->tog_out;
    g_msc_devs[slot].mps_in = mi;
    g_msc_devs[slot].mps_out = mo;
    g_msc_devs[slot].next_tag = 1u;
    g_msc_devs[slot].detached = false;
    mutex_init(&g_msc_devs[slot].lock);
    g_msc_devs[slot].used = true;
    char name[12];
    snprintf(name, sizeof(name), "usbd%d", slot);
    int bid = blk_register(name, cfg->block_size, cfg->num_blocks, &usb_msc_blk_ops,
                           &g_msc_devs[slot], false);
    if (bid < 0) {
        g_msc_devs[slot].used = false;
        return bid;
    }
    g_msc_devs[slot].blk_id = bid;
    storage_notify_hotplug(bid, true);
    return bid;
}

void usb_msc_unregister_blk(int blk_id)
{
    if (blk_id < 0) return;
    storage_notify_hotplug(blk_id, false);
    /* Flush & unregister block device BEFORE marking detached so dirty cached blocks can be written back */
    (void)blk_unregister(blk_id);
    for (int i = 0; i < 2; i++) {
        if (g_msc_devs[i].used && g_msc_devs[i].blk_id == blk_id) {
            mutex_lock(&g_msc_devs[i].lock);
            g_msc_devs[i].detached = true;
            g_msc_devs[i].used = false;
            g_msc_devs[i].blk_id = -1;
            mutex_unlock(&g_msc_devs[i].lock);
            break;
        }
    }
}

/* ---- Compact freestanding read-only FAT32 VFS driver (refcounted multi-mount, zero leak) ---- */
#include <dyad/vfs.h>
#include <dyad/mm.h>

#define FAT32_MAX_DIR_CLUS 256u
#define FAT32_MAX_MOUNTS   4

struct fat32_mnt {
    int blk_id;
    uint32_t generation;
    struct fat32_info info;
    uint32_t max_clus;
    uint16_t open_fds;
    uint8_t  used;
    uint8_t  unmounted;
    char     path[32];
};

static struct fat32_mnt g_fat_mnts[FAT32_MAX_MOUNTS];
static spinlock_t g_fat_lock = SPINLOCK_INIT;

static uint32_t fat32_clus_to_lba(const struct fat32_info *in, uint32_t clus)
{
    return in->first_data_sec + (clus - 2u) * (uint32_t)in->sec_per_clus;
}

static bool fat32_is_eoc(uint32_t c) { return c >= 0x0ffffff8u; }

/* Returns: 0 = valid next cluster in *next_out, 1 = EOC, <0 = error (-EIO/-EBADMSG) */
static int fat32_next_clus(const struct fat32_mnt *m, uint32_t clus, uint32_t *next_out)
{
    if (!m || clus < 2u || (m->max_clus >= 2u && clus > m->max_clus)) return -EBADMSG;
    if (clus > (UINT32_MAX / 4u)) return -EBADMSG;
    uint32_t fat_off = clus * 4u;
    uint32_t fat_sec_off = fat_off / 512u;
    if (fat_sec_off >= m->info.fat_size) return -EBADMSG;
    if (fat_sec_off > UINT32_MAX - (uint32_t)m->info.rsvd_secs) return -EBADMSG;
    uint32_t sec = (uint32_t)m->info.rsvd_secs + fat_sec_off;
    uint32_t ent = fat_off % 512u;
    uint8_t buf[512];
    if (blk_read_generation(m->blk_id, m->generation, sec, 1u, buf) < 0) return -EIO;
    uint32_t v = le32(buf + ent) & 0x0fffffffu;
    if (fat32_is_eoc(v)) return 1;
    if (v < 2u || v == 0x0ffffff7u || (m->max_clus >= 2u && v > m->max_clus)) return -EBADMSG;
    if (next_out) *next_out = v;
    return 0;
}

/* Floyd tortoise-hare cycle step helper for arbitrary-length FAT chain cycles */
static int fat32_chain_step_checked(const struct fat32_mnt *m, uint32_t *cur,
                                    uint32_t *fast, bool *fast_eoc)
{
    uint32_t nc = 0;
    int nr = fat32_next_clus(m, *cur, &nc);
    if (nr != 0) return nr;
    *cur = nc;
    if (!*fast_eoc) {
        for (int s = 0; s < 2; s++) {
            uint32_t fnc = 0;
            int fnr = fat32_next_clus(m, *fast, &fnc);
            if (fnr == 1) { *fast_eoc = true; break; }
            if (fnr < 0) return fnr;
            *fast = fnc;
        }
        if (!*fast_eoc && *fast == *cur) return -EBADMSG; /* multi-cluster cycle detected */
    }
    return 0;
}

static bool fat32_ci_eq(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return false;
        a++; b++;
    }
    return *a == *b;
}

static void fat32_fmt_83(const uint8_t d[11], char out[13])
{
    int p = 0;
    for (int i = 0; i < 8 && d[i] != ' '; i++) out[p++] = (char)(d[i] >= 'A' && d[i] <= 'Z' ? d[i] + 32 : d[i]);
    int elen = 0;
    for (int i = 8; i < 11 && d[i] != ' '; i++) elen++;
    if (elen > 0) {
        out[p++] = '.';
        for (int i = 8; i < 8 + elen; i++) out[p++] = (char)(d[i] >= 'A' && d[i] <= 'Z' ? d[i] + 32 : d[i]);
    }
    out[p] = '\0';
}

static int fat32_lookup(const struct fat32_mnt *m, const char *path, uint32_t *clus_out,
                        uint32_t *size_out, bool *is_dir_out)
{
    if (!m || !path) return -EINVAL;
    while (*path == '/') path++;
    if (!*path) {
        if (clus_out) *clus_out = m->info.root_clus;
        if (size_out) *size_out = 0;
        if (is_dir_out) *is_dir_out = true;
        return 0;
    }
    uint32_t dir_clus = m->info.root_clus;
    uint8_t sec[512];
    char comp[32];
    while (*path) {
        int cl = 0;
        while (*path && *path != '/' && cl < 31) comp[cl++] = *path++;
        if (*path && *path != '/') return -ENAMETOOLONG;
        comp[cl] = '\0';
        while (*path == '/') path++;
        bool matched = false;
        uint32_t c = dir_clus;
        uint32_t fast = dir_clus;
        bool fast_eoc = false;
        for (uint32_t hop = 0; hop < FAT32_MAX_DIR_CLUS; hop++) {
            if (c < 2u || (m->max_clus >= 2u && c > m->max_clus)) return -EBADMSG;
            uint32_t lba0 = fat32_clus_to_lba(&m->info, c);
            for (uint32_t s = 0; s < m->info.sec_per_clus; s++) {
                if (blk_read_generation(m->blk_id, m->generation, lba0 + s, 1u, sec) < 0) return -EIO;
                for (int off = 0; off < 512; off += 32) {
                    const uint8_t *e = sec + off;
                    if (e[0] == 0x00u) return -ENOENT;
                    if (e[0] == 0xe5u || e[11] == 0x0fu || (e[11] & 0x08u)) continue;
                    char nm[13];
                    fat32_fmt_83(e, nm);
                    if (fat32_ci_eq(nm, comp)) {
                        uint32_t fc = ((uint32_t)le16(e + 20) << 16) | le16(e + 26);
                        uint32_t fsz = le32(e + 28);
                        bool idir = (e[11] & 0x10u) != 0;
                        if (idir && fc == 0u) fc = m->info.root_clus; /* FAT32 '..' pointing to root */
                        if (!*path) {
                            if (clus_out) *clus_out = fc;
                            if (size_out) *size_out = fsz;
                            if (is_dir_out) *is_dir_out = idir;
                            return 0;
                        }
                        if (!idir) return -ENOTDIR;
                        dir_clus = fc;
                        matched = true;
                        break;
                    }
                }
                if (matched) break;
            }
            if (matched) break;
            int nr = fat32_chain_step_checked(m, &c, &fast, &fast_eoc);
            if (nr == 1) break;
            if (nr < 0) return nr;
        }
        if (!matched) return -ENOENT;
    }
    return -ENOENT;
}

struct fat32_cursor {
    uint32_t index, clus, fast;
    bool fast_eoc;
};

struct fat32_fd {
    struct fat32_mnt *mnt;
    uint32_t clus;
    uint32_t size;
    struct fat32_cursor cursor;
    struct mutex pos_lock;
};

static int fat32_vfs_open(struct vfs_mount *mnt, struct vfs_file *f, const char *path, int flags, int mode)
{
    (void)mode;
    if (!mnt || !mnt->priv) return -ENODEV;
    struct fat32_mnt *m = mnt->priv;
    if ((flags & DYAD_O_ACCMODE) != DYAD_O_RDONLY || (flags & (DYAD_O_CREAT | DYAD_O_TRUNC | DYAD_O_APPEND)))
        return -EROFS;
    uint32_t fl = spin_lock_irqsave(&g_fat_lock);
    if (!m->used || m->unmounted) {
        spin_unlock_irqrestore(&g_fat_lock, fl);
        return -ENODEV;
    }
    m->open_fds++;
    spin_unlock_irqrestore(&g_fat_lock, fl);

    uint32_t clus = 0, sz = 0; bool is_dir = false;
    int r = fat32_lookup(m, path, &clus, &sz, &is_dir);
    if (r < 0) goto err_ref;
    if ((flags & DYAD_O_DIRECTORY) && !is_dir) { r = -ENOTDIR; goto err_ref; }
    struct fat32_fd *fd = kmalloc(sizeof(*fd), MEM_KERNEL);
    if (!fd) { r = -ENOMEM; goto err_ref; }
    fd->mnt = m;
    fd->clus = clus;
    fd->size = sz;
    fd->cursor = (struct fat32_cursor){ .clus = clus, .fast = clus };
    mutex_init(&fd->pos_lock);
    f->is_dir = is_dir;
    f->priv = fd;
    f->pos = 0;
    return 0;
err_ref:
    fl = spin_lock_irqsave(&g_fat_lock);
    if (m->open_fds > 0u) {
        m->open_fds--;
        if (m->open_fds == 0u && m->unmounted) m->used = 0u;
    }
    spin_unlock_irqrestore(&g_fat_lock, fl);
    return r;
}

static int fat32_vfs_close(struct vfs_file *f)
{
    if (f && f->priv) {
        struct fat32_fd *fd = f->priv;
        if (fd->mnt) {
            uint32_t fl = spin_lock_irqsave(&g_fat_lock);
            if (fd->mnt->open_fds > 0u) {
                fd->mnt->open_fds--;
                if (fd->mnt->open_fds == 0u && fd->mnt->unmounted)
                    fd->mnt->used = 0u;
            }
            spin_unlock_irqrestore(&g_fat_lock, fl);
        }
        kfree(fd);
        f->priv = NULL;
    }
    return 0;
}

static ssize_t fat32_read_locked(struct vfs_file *f, struct fat32_fd *fd, void *buf, size_t n)
{
    if (f->pos < 0 || !fd->mnt) return -EINVAL;
    if (!n || (uint64_t)f->pos >= fd->size) return 0;
    struct fat32_mnt *m = fd->mnt;
    uint32_t pos = (uint32_t)f->pos;
    size_t rem = MIN(n, (size_t)(fd->size - pos));
    uint32_t clus_bytes = (uint32_t)m->info.sec_per_clus * 512u;
    struct fat32_cursor cur = fd->cursor;
    if (pos / clus_bytes < cur.index) cur = (struct fat32_cursor){ .clus = fd->clus, .fast = fd->clus };
    uint8_t sec[512];
    size_t done = 0;
    int error = 0;
    while (done < rem) {
        uint32_t index = pos / clus_bytes;
        while (cur.index < index) {
            error = fat32_chain_step_checked(m, &cur.clus, &cur.fast, &cur.fast_eoc);
            if (error) goto finish;
            cur.index++;
        }
        if (cur.clus < 2u) { error = -EBADMSG; break; }
        fd->cursor = cur;
        uint32_t in_clus = pos % clus_bytes;
        uint32_t lba = fat32_clus_to_lba(&m->info, cur.clus) + in_clus / 512u;
        if (blk_read_generation(m->blk_id, m->generation, lba, 1u, sec) < 0) { error = -EIO; break; }
        uint32_t off = in_clus % 512u;
        size_t take = MIN(rem - done, sizeof(sec) - off);
        memcpy((uint8_t *)buf + done, sec + off, take);
        done += take;
        pos += (uint32_t)take;
    }
finish:
    f->pos += (off_t)done;
    return done ? (ssize_t)done : (error > 0 ? -EBADMSG : error);
}

static ssize_t fat32_vfs_read(struct vfs_file *f, void *buf, size_t n)
{
    if (f->is_dir) return -EISDIR;
    struct fat32_fd *fd = f->priv;
    if (!fd || (n && !buf)) return -EINVAL;
    mutex_lock(&fd->pos_lock);
    ssize_t r = fat32_read_locked(f, fd, buf, n);
    mutex_unlock(&fd->pos_lock);
    return r;
}

static int fat32_getdents_locked(struct vfs_file *f, struct fat32_fd *fd, struct dyad_dirent *buf, size_t n)
{
    if (f->pos < 0 || !fd->mnt) return -EINVAL;
    if ((uint64_t)f->pos > UINT32_MAX) return 0;
    struct fat32_mnt *m = fd->mnt;
    int max = (int)(n / sizeof(*buf));
    int written = 0;
    uint32_t target = (uint32_t)f->pos;
    uint32_t idx = 0;
    uint32_t c = fd->clus;
    uint32_t fast = fd->clus;
    bool fast_eoc = false;
    uint8_t sec[512];
    for (uint32_t hop = 0; hop < FAT32_MAX_DIR_CLUS && written < max; hop++) {
        if (c < 2u) return written ? (written * (int)sizeof(*buf)) : -EBADMSG;
        uint32_t lba0 = fat32_clus_to_lba(&m->info, c);
        for (uint32_t s = 0; s < m->info.sec_per_clus && written < max; s++) {
            if (blk_read_generation(m->blk_id, m->generation, lba0 + s, 1u, sec) < 0)
                return written ? (written * (int)sizeof(*buf)) : -EIO;
            for (int off = 0; off < 512 && written < max; off += 32) {
                const uint8_t *e = sec + off;
                if (e[0] == 0x00u) goto done_dir;
                if (e[0] == 0xe5u || e[11] == 0x0fu || (e[11] & 0x08u)) continue;
                if (idx++ < target) continue;
                buf[written].d_ino = ((uint32_t)le16(e + 20) << 16) | le16(e + 26);
                buf[written].d_reclen = sizeof(*buf);
                buf[written].d_type = (e[11] & 0x10u) ? DYAD_DT_DIR : DYAD_DT_REG;
                fat32_fmt_83(e, buf[written].d_name);
                written++;
                f->pos++;
            }
        }
        if (written >= max) break;
        int nr = fat32_chain_step_checked(m, &c, &fast, &fast_eoc);
        if (nr == 1) break;
        if (nr < 0) return written ? (written * (int)sizeof(*buf)) : nr;
    }
done_dir:
    return written * (int)sizeof(*buf);
}

static int fat32_vfs_getdents(struct vfs_file *f, struct dyad_dirent *buf, size_t n)
{
    if (!f->is_dir) return -ENOTDIR;
    struct fat32_fd *fd = f->priv;
    if (!fd || !buf || n < sizeof(*buf)) return -EINVAL;
    mutex_lock(&fd->pos_lock);
    int r = fat32_getdents_locked(f, fd, buf, n);
    mutex_unlock(&fd->pos_lock);
    return r;
}

static int fat32_vfs_fstat(struct vfs_file *f, struct dyad_stat *st)
{
    if (!st) return -EINVAL;
    struct fat32_fd *fd = f->priv;
    memset(st, 0, sizeof(*st));
    st->st_mode = f->is_dir ? DYAD_S_IFDIR : DYAD_S_IFREG;
    st->st_size = fd ? fd->size : 0u;
    return 0;
}

static int fat32_vfs_stat(struct vfs_mount *mnt, const char *path, struct dyad_stat *st)
{
    if (!st || !path || !mnt || !mnt->priv) return -EINVAL;
    struct fat32_mnt *m = mnt->priv;
    uint32_t fl = spin_lock_irqsave(&g_fat_lock);
    bool alive = (m->used && !m->unmounted);
    spin_unlock_irqrestore(&g_fat_lock, fl);
    if (!alive) return -ENODEV;
    uint32_t clus = 0, sz = 0; bool is_dir = false;
    int r = fat32_lookup(m, path, &clus, &sz, &is_dir);
    if (r < 0) return r;
    memset(st, 0, sizeof(*st));
    st->st_mode = is_dir ? DYAD_S_IFDIR : DYAD_S_IFREG;
    st->st_size = sz;
    return 0;
}

static off_t fat32_vfs_lseek(struct vfs_file *f, off_t off, int whence)
{
    struct fat32_fd *fd = f->priv;
    if (!fd) return -EINVAL;
    mutex_lock(&fd->pos_lock);
    off_t base = whence == DYAD_SEEK_SET ? 0 :
                 whence == DYAD_SEEK_CUR ? f->pos :
                 whence == DYAD_SEEK_END ? (off_t)fd->size : -1;
    off_t result = -EINVAL;
    if (base >= 0 && off >= -base && off <= INT64_MAX - base)
        result = f->pos = base + off;
    mutex_unlock(&fd->pos_lock);
    return result;
}

static const struct vfs_ops fat32_vfs_ops = {
    .open = fat32_vfs_open, .close = fat32_vfs_close, .read = fat32_vfs_read, .lseek = fat32_vfs_lseek,
    .fstat = fat32_vfs_fstat, .stat = fat32_vfs_stat, .getdents = fat32_vfs_getdents,
};

int fat32_mount(int blk_id, const char *mount_path)
{
    if (!mount_path || !mount_path[0]) return -EINVAL;
    if (strlen(mount_path) >= sizeof(g_fat_mnts[0].path)) return -ENAMETOOLONG;
    uint32_t block_size, blocks, generation;
    int r = blk_media_info(blk_id, &block_size, &blocks, &generation);
    if (r < 0) return r;
    if (block_size != 512u) return -EOPNOTSUPP;
    uint8_t sec0[512];
    r = blk_read_generation(blk_id, generation, 0u, 1u, sec0);
    if (r < 0) return r;
    struct fat32_info info;
    r = fat32_parse_bpb(sec0, &info);
    if (r < 0) return r;
    uint32_t total = le32(sec0 + 32);
    if (!total) total = le16(sec0 + 19);
    if (total > blocks || total <= info.first_data_sec) return -EBADMSG;
    uint32_t data_clusters = (total - info.first_data_sec) / info.sec_per_clus;
    if (!data_clusters) return -EBADMSG;
    uint32_t fl = spin_lock_irqsave(&g_fat_lock);
    int slot = -1;
    for (int i = 0; i < FAT32_MAX_MOUNTS; i++) {
        struct fat32_mnt *entry = &g_fat_mnts[i];
        if (entry->used && !entry->unmounted && strcmp(entry->path, mount_path) == 0) {
            spin_unlock_irqrestore(&g_fat_lock, fl);
            return -EEXIST;
        }
        if (!entry->used && slot < 0) slot = i;
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&g_fat_lock, fl);
        return -ENOSPC;
    }
    struct fat32_mnt *m = &g_fat_mnts[slot];
    memset(m, 0, sizeof(*m));
    m->blk_id = blk_id;
    m->generation = generation;
    m->info = info;
    /* Bound clusters by overflow-checked FAT capacity, BPB total-sectors data region, and FAT32 max cluster */
    uint32_t fat_cap = (info.fat_size > (UINT32_MAX / 128u)) ? UINT32_MAX : (info.fat_size * 128u);
    uint32_t fat_max = (fat_cap > 2u) ? (fat_cap - 1u) : 2u;
    if (fat_max > 0x0ffffff6u) fat_max = 0x0ffffff6u;
    m->max_clus = MIN(data_clusters + 1u, fat_max);
    if (info.root_clus > m->max_clus) {
        spin_unlock_irqrestore(&g_fat_lock, fl);
        return -EBADMSG;
    }
    strlcpy(m->path, mount_path, sizeof(m->path));
    m->used = 1u;
#ifndef HOST_TEST
    r = vfs_mount(mount_path, &fat32_vfs_ops, m);
    if (r < 0) m->used = 0u;
#else
    (void)fat32_vfs_ops;
#endif
    spin_unlock_irqrestore(&g_fat_lock, fl);
    return r;
}

int fat32_unmount(const char *mount_path)
{
    if (!mount_path || !mount_path[0]) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_fat_lock);
    int r = -ENOENT;
    for (int i = 0; i < FAT32_MAX_MOUNTS; i++) {
        struct fat32_mnt *m = &g_fat_mnts[i];
        if (!m->used || m->unmounted || strcmp(m->path, mount_path) != 0)
            continue;
#ifndef HOST_TEST
        r = vfs_unmount(mount_path);
        if (r < 0) break;
#endif
        if (m->open_fds == 0u) m->used = 0u;
        else m->unmounted = 1u;
        r = 0;
        break;
    }
    spin_unlock_irqrestore(&g_fat_lock, fl);
    return r;
}
