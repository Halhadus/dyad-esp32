/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "lfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BLOCK_BYTES = 4096, BLOCKS = 0x330000 / BLOCK_BYTES };
static unsigned char image[BLOCK_BYTES * BLOCKS];

static int read_block(const struct lfs_config *c, lfs_block_t b, lfs_off_t off, void *buf, lfs_size_t len)
{
    (void)c;
    if (b >= BLOCKS || off > BLOCK_BYTES || len > BLOCK_BYTES - off) return LFS_ERR_IO;
    memcpy(buf, image + b * BLOCK_BYTES + off, len);
    return 0;
}
static int program_block(const struct lfs_config *c, lfs_block_t b, lfs_off_t off, const void *buf, lfs_size_t len)
{
    (void)c;
    if (b >= BLOCKS || off > BLOCK_BYTES || len > BLOCK_BYTES - off) return LFS_ERR_IO;
    unsigned char *dst = image + b * BLOCK_BYTES + off;
    const unsigned char *src = buf;
    for (size_t i = 0; i < len; i++) dst[i] &= src[i];
    return 0;
}
static int erase_block(const struct lfs_config *c, lfs_block_t b)
{
    (void)c;
    if (b >= BLOCKS) return LFS_ERR_IO;
    memset(image + b * BLOCK_BYTES, 0xff, BLOCK_BYTES);
    return 0;
}
static int sync_blocks(const struct lfs_config *c) { (void)c; return 0; }

static int add_binary(lfs_t *fs, const char *source)
{
    const char *name = strrchr(source, '/');
    name = name ? name + 1 : source;
    char dest[96];
    int n = snprintf(dest, sizeof(dest), "/bin/%s", name);
    if (n < 0 || (size_t)n >= sizeof(dest)) return -1;
    FILE *in = fopen(source, "rb");
    if (!in) return -1;
    lfs_file_t file;
    int r = lfs_file_open(fs, &file, dest, LFS_O_WRONLY | LFS_O_CREAT | LFS_O_EXCL);
    if (r == 0) {
        char buf[1024];
        size_t got;
        while ((got = fread(buf, 1, sizeof(buf), in))) {
            if (lfs_file_write(fs, &file, buf, got) != (lfs_ssize_t)got) { r = -1; break; }
        }
        if (ferror(in)) r = -1;
        if (lfs_file_close(fs, &file) < 0) r = -1;
    }
    fclose(in);
    return r;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s IMAGE [ELF ...]\n", argv[0]); return 2; }
    memset(image, 0xff, sizeof(image));
    struct lfs_config cfg = {
        .read = read_block, .prog = program_block, .erase = erase_block, .sync = sync_blocks,
        .read_size = 16, .prog_size = 32, .block_size = BLOCK_BYTES, .block_count = BLOCKS,
        .block_cycles = 500, .cache_size = 512, .inline_max = 256, .lookahead_size = 256
    };
    lfs_t fs;
    if (lfs_format(&fs, &cfg) < 0 || lfs_mount(&fs, &cfg) < 0) return 1;
    if (lfs_mkdir(&fs, "/bin") < 0 || lfs_mkdir(&fs, "/tmp") < 0 || lfs_mkdir(&fs, "/etc") < 0) return 1;
    for (int i = 2; i < argc; i++) {
        if (add_binary(&fs, argv[i]) < 0) { fprintf(stderr, "cannot add %s\n", argv[i]); return 1; }
    }
    if (lfs_unmount(&fs) < 0) return 1;
    FILE *out = fopen(argv[1], "wb");
    if (!out) { perror(argv[1]); return 1; }
    bool ok = fwrite(image, 1, sizeof(image), out) == sizeof(image);
    return fclose(out) || !ok;
}
