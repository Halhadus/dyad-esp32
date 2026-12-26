/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_BLOCK_H
#define DYAD_BLOCK_H

#include <dyad/kernel.h>

#define BLK_MAX_DEVS 8

enum io_sched_policy {
    IO_SCHED_FIFO = 0,
    IO_SCHED_DEADLINE,
    IO_SCHED_PRIO,
};

struct blk_ops {
    int (*read_blocks)(void *priv, uint32_t lba, uint32_t count, void *buf);
    int (*write_blocks)(void *priv, uint32_t lba, uint32_t count, const void *buf);
    int (*sync)(void *priv);
};

struct blk_stats {
    uint64_t read_blocks;
    uint64_t write_blocks;
    uint64_t bytes_read;
    uint64_t bytes_written;
    uint32_t merges;
    uint32_t errors;
    uint32_t crc_failures;
    uint32_t cache_hits;
    uint32_t cache_misses;
    uint32_t writebacks;
};

#define BLK_REQ_MAX 16

struct blk_part {
    uint8_t  type;
    bool     bootable;
    uint32_t start_lba;
    uint32_t num_sectors;
};

typedef void (*blk_done_cb_t)(int status, void *arg);

void blk_init(void);
int  blk_register(const char *name, uint32_t block_size, uint32_t num_blocks,
                  const struct blk_ops *ops, void *priv, bool read_only);
int  blk_unregister(int id);
int  blk_find(const char *name);
int  blk_read(int id, uint32_t lba, uint32_t count, void *buf);
int  blk_media_info(int id, uint32_t *block_size, uint32_t *count, uint32_t *generation);
int  blk_read_generation(int id, uint32_t generation, uint32_t lba, uint32_t count, void *buf);
int  blk_write(int id, uint32_t lba, uint32_t count, const void *buf);
int  blk_write_generation(int id, uint32_t generation, uint32_t lba, uint32_t count, const void *buf);
int  blk_submit_async(int id, bool write, uint32_t lba, uint32_t count,
                      void *buf, uint8_t prio, blk_done_cb_t cb, void *arg);
int  blk_run_queue(void);
uint32_t blk_queue_depth(void);
int  blk_probe_mbr(int id, struct blk_part *parts, int max_parts);
int  blk_read_ahead(int id, uint32_t lba, uint32_t count);
int  blk_sync(int id);
void blk_set_io_sched(enum io_sched_policy pol);
void blk_get_stats(int id, struct blk_stats *out);
int  blk_format(char *buf, size_t n);

#endif
