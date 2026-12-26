/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_GPT_FAT_H
#define DYAD_GPT_FAT_H

#include <dyad/kernel.h>

struct gpt_part {
    uint64_t first_lba;
    uint64_t last_lba;
    uint8_t  type_guid[16];
    uint8_t  active;
};

struct fat32_info {
    uint16_t bytes_per_sec;
    uint8_t  sec_per_clus;
    uint16_t rsvd_secs;
    uint8_t  num_fats;
    uint32_t fat_size;
    uint32_t root_clus;
    uint32_t first_data_sec;
};

int blk_probe_gpt(int blk_id, struct gpt_part *out, int max_parts);
int fat32_parse_bpb(const uint8_t sec0[512], struct fat32_info *out);
int fat32_mount(int blk_id, const char *mount_path);
int fat32_unmount(const char *mount_path);

/* USB MSC Bulk-Only Transport (BOT) / SCSI host helpers */
struct msc_cbw {
    uint32_t tag;
    uint32_t data_len;
    uint8_t  flags;
    uint8_t  lun;
    uint8_t  cb_len;
    uint8_t  cb[16];
};

int  msc_build_cbw(uint8_t out[31], const struct msc_cbw *cbw);
int  msc_parse_csw(const uint8_t in[13], uint32_t expect_tag, uint32_t *residue, uint8_t *status);
void msc_cdb_read10(uint8_t cdb[10], uint32_t lba, uint16_t blocks);
void msc_cdb_write10(uint8_t cdb[10], uint32_t lba, uint16_t blocks);
void msc_cdb_test_unit_ready(uint8_t cdb[6]);
void msc_cdb_read_cap10(uint8_t cdb[10]);
void msc_cdb_read_cap16(uint8_t cdb[16]);
void msc_cdb_request_sense(uint8_t cdb[6], uint8_t alloc_len);

/* USB MSC BOT block device bridge */
struct usb_msc_cfg {
    int      ch;
    uint8_t  addr;
    uint8_t  ep_in;
    uint8_t  ep_out;
    uint8_t  lun;
    uint8_t  tog_in;
    uint8_t  tog_out;
    uint16_t mps;
    uint16_t mps_in;
    uint16_t mps_out;
    uint32_t num_blocks;
    uint32_t block_size;
};
int  usb_msc_probe_capacity(int ch, uint8_t addr, uint8_t ep_in, uint8_t ep_out,
                            uint8_t lun, uint16_t mps_in, uint16_t mps_out,
                            uint8_t *tog_in_io, uint8_t *tog_out_io,
                            uint32_t *num_blocks_out, uint32_t *block_size_out);
int  usb_msc_register_blk(const struct usb_msc_cfg *cfg);
void usb_msc_unregister_blk(int blk_id);

/* Storage hotplug notification */
typedef void (*storage_hp_cb_t)(int blk_id, bool inserted, void *arg);
int  storage_hp_subscribe(storage_hp_cb_t cb, void *arg);
void storage_notify_hotplug(int blk_id, bool inserted);

#endif
