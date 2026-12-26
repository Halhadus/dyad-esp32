/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_FLASH_H
#define DYAD_FLASH_H

#include <dyad/kernel.h>

#define FLASH_SECTOR_SIZE 4096u

int  flash_init(void);
bool flash_is_encrypted(void);
bool flash_secure_boot_enabled(void);
int  flash_read(uint32_t addr, void *buf, size_t len);
int  flash_write(uint32_t addr, const void *buf, size_t len);
int  flash_erase_sector(uint32_t addr);
int  flash_erase_range(uint32_t addr, size_t len);

#endif
