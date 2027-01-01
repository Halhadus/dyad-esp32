/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <assert.h>
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/proc.h>
#include "../kernel/sched/elf.c"

static uint8_t pool[4096] __aligned(16);
static uint8_t image[128] __aligned(16);
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t f) { (void)f; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }
void cache_sync_range(void *addr, size_t len, int flags) { (void)addr; (void)len; (void)flags; }
static void put16(size_t at, uint16_t val) { memcpy(image + at, &val, 2); }
static void put32(size_t at, uint32_t val) { memcpy(image + at, &val, 4); }

int main(void)
{
    heap_init(); slab_init(); heap_add_region(pool, sizeof(pool), MEM_INTERNAL);
    memcpy(image, "\177ELF\1\1\1", 7);
    put16(16, 2); put16(18, 94); put32(20, 1); put32(24, 4); put32(28, 52);
    put16(40, 52); put16(42, 32); put16(44, 1);
    put32(52, 1); put32(56, 84); put32(68, 8); put32(72, 16); put32(76, 5);
    memset(image + 84, 0x5a, 8);
    void *entry = NULL, *base = NULL; size_t size = 0;
    struct elf_alloc *al = NULL;
    assert(elf_load_internal(image, sizeof(image), &entry, &base, &size, false, &al, NULL, NULL) == -ENOEXEC);
    assert(!al && !base && !entry);
    put32(28, UINT32_MAX); assert(elf_load_internal(image, sizeof(image), &entry, &base, &size, false, &al, NULL, NULL) == -ENOEXEC);
    put32(28, 52); put32(68, 17); assert(elf_load_internal(image, sizeof(image), &entry, &base, &size, false, &al, NULL, NULL) == -ENOEXEC);
    put32(68, 8); put32(24, 16); assert(elf_load_internal(image, sizeof(image), &entry, &base, &size, false, &al, NULL, NULL) == -ENOEXEC);
    put32(24, 4); put32(60, UINT32_MAX - 2); assert(elf_load_internal(image, sizeof(image), &entry, &base, &size, false, &al, NULL, NULL) == -ENOEXEC);
    puts("[PASS] ELF32 rejects fixed normal executables and malformed headers");
    return 0;
}
