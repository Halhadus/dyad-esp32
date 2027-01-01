/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_XIPFS_H
#define DYAD_XIPFS_H
#include <dyad/kernel.h>

#define XIP_FLASH_ALIAS 0x06000000u
int xipfs_init(void);
size_t xipfs_ram_reserved(void);
void xipfs_stats(size_t *bytes, unsigned *count);
/* Only returns pointers to immutable files in the authenticated kernel image. */
bool xipfs_elf(int fd, const uint8_t **bytes, size_t *size, uint8_t digest[32]);
#endif
