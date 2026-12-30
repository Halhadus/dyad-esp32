/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include "../kernel/fs/gpt_fat.c"

#define SECTORS 12u
static uint8_t disk[SECTORS][512];
static uint32_t failed_lba = UINT32_MAX;
static unsigned fat_reads;
static bool locked;

void mutex_lock(struct mutex *m) { assert(m && !locked); locked = true; }
void mutex_unlock(struct mutex *m) { assert(m && locked); locked = false; }

int blk_read_generation(int id, uint32_t gen, uint32_t lba, uint32_t count, void *buf)
{
    assert(locked);
    assert(id == 2 && gen == 7 && lba < SECTORS && count == 1);
    if (lba == 1u) fat_reads++;
    if (lba == failed_lba) return -EIO;
    memcpy(buf, disk[lba], sizeof(disk[0]));
    return 0;
}

static void set_chain(uint8_t after_second)
{
    disk[1][3 * 4] = 4;
    disk[1][4 * 4] = after_second;
    memset(disk[1] + 5 * 4, 0xff, 4);
}

int main(void)
{
    struct fat32_mnt mnt = {
        .blk_id = 2, .generation = 7, .info = {
            .sec_per_clus = 1, .rsvd_secs = 1, .fat_size = 1, .first_data_sec = 2,
        }, .max_clus = SECTORS - 1,
    };
    struct fat32_fd fd = { .mnt = &mnt, .clus = 3, .size = 3 * 512, .cursor = { .clus = 3, .fast = 3 } };
    struct vfs_file file = { .priv = &fd };
    uint8_t buf[3 * 512];
    set_chain(5);
    memset(disk[3], 'A', 512);
    memset(disk[4], 'B', 512);
    memset(disk[5], 'C', 512);
    assert(fat32_vfs_read(&file, NULL, 0) == 0);

    failed_lba = 4;
    assert(fat32_vfs_read(&file, buf, sizeof(buf)) == 512);
    assert(file.pos == 512 && buf[511] == 'A');
    assert(fat32_vfs_read(&file, buf, sizeof(buf)) == -EIO && file.pos == 512);
    failed_lba = UINT32_MAX;
    assert(fat32_vfs_read(&file, buf, sizeof(buf)) == 1024);
    assert(buf[0] == 'B' && buf[511] == 'B' && buf[512] == 'C' && buf[1023] == 'C');
    assert(file.pos == 1536 && fat_reads == 5);
    assert(fat32_vfs_read(&file, buf, sizeof(buf)) == 0);

    assert(fat32_vfs_lseek(&file, 510, DYAD_SEEK_SET) == 510);
    assert(fat32_vfs_read(&file, buf, 4) == 4 && memcmp(buf, "AABB", 4) == 0);
    assert(fat32_vfs_lseek(&file, INT64_MIN, DYAD_SEEK_CUR) == -EINVAL && file.pos == 514);
    assert(fat32_vfs_lseek(&file, INT64_MAX, DYAD_SEEK_END) == -EINVAL && file.pos == 514);

    /* Backward seek restarts the cycle detector with the directory's first cluster. */
    set_chain(3);
    assert(fat32_vfs_lseek(&file, 0, DYAD_SEEK_SET) == 0);
    assert(fat32_vfs_read(&file, buf, sizeof(buf)) == 1024 && file.pos == 1024);
    assert(fat32_vfs_read(&file, buf, sizeof(buf)) == -EBADMSG && file.pos == 1024);
    puts("[PASS] FAT32 sequential reads, short read retry, backward seek and loop detection");
}
