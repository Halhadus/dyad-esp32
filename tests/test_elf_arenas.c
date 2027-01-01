/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <assert.h>
#include <sys/mman.h>
#include "../kernel/sched/elf.c"

uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t f) { (void)f; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { return __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL); }
static bool world_available = true;
bool arch_world_available(void) { return world_available; }
void arch_world_vectors(unsigned arena) { *(uint32_t *)(uintptr_t)(APP_IRAM + arena * APP_IRAM_SIZE) = 0x12345678; }

static struct {
    struct elf32_ehdr eh;
    struct elf32_phdr ph[2];
    uint32_t payload[2];
} image;

static int load(unsigned arena, bool protected, uint32_t code, uint32_t data, void **base, size_t *size)
{
    memset(&image, 0, sizeof(image));
    struct elf32_ehdr *e = &image.eh;
    memcpy(e->e_ident, "\177ELF\1\1\1", 7);
    e->e_type = 2; e->e_machine = EM_XTENSA; e->e_version = 1;
    e->e_ehsize = sizeof(*e); e->e_phoff = sizeof(*e);
    e->e_phentsize = sizeof(image.ph[0]); e->e_phnum = 2;
    e->e_entry = APP_IRAM + arena * APP_IRAM_SIZE + (protected ? PROC_WORLD1_VECTOR_SIZE : 0);
    uint32_t dram = protected ? (uintptr_t)proc_protected_data(arena) : APP_XIP_DRAM_BASE + arena * APP_DRAM_SIZE;
    uint32_t offset = offsetof(__typeof__(image), payload);
    image.ph[0] = (struct elf32_phdr){PT_LOAD, offset, e->e_entry, 0, 4, code, 5, 4};
    image.ph[1] = (struct elf32_phdr){PT_LOAD, offset + 4, dram, 0, 4, data, 6, 4};
    image.payload[0] = 0x11223344; image.payload[1] = 0xaabbccdd;
    void *entry;
    return elf_load_internal(&image, sizeof(image), &entry, base, size, protected, NULL, NULL, NULL);
}

int main(void)
{
    const size_t iram_len = APP_ARENAS * APP_IRAM_SIZE;
    const size_t data_len = APP_ARENAS * APP_DRAM_SIZE;
    void *iram = (void *)(uintptr_t)APP_IRAM;
    void *protected_data = proc_protected_data(0);
    size_t protected_len = APP_ARENAS * PROC_WORLD1_STRIDE;
    assert(mmap(iram, iram_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == iram);
    assert(mmap(protected_data, protected_len + data_len, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == protected_data);
    void *a, *b, *c, *unused; size_t sz;
    assert(load(0, false, 4, 4, &unused, &sz) == -ENOEXEC);
    world_available = false;
    assert(load(0, true, 4, 4, &unused, &sz) == -EOPNOTSUPP);
    world_available = true;
    elf_sram_pool_lockout(true);
    assert(load(0, true, 4, 4, &unused, &sz) == -EOPNOTSUPP);
    elf_sram_pool_lockout(false);
    assert(load(0, true, APP_IRAM_SIZE + 4, APP_DRAM_SIZE * 2, &a, &sz) == 0);
    assert(sz == 2 * (APP_IRAM_SIZE + APP_DRAM_SIZE));
    assert(load(1, true, 4, 4, &unused, &sz) == -EBUSY);
    assert(load(2, true, 4, 4, &b, &sz) == 0);
    assert(load(3, true, 4, 4, &c, &sz) == 0);
    assert(load(3, true, APP_IRAM_SIZE + 4, 4, &unused, &sz) == -ENOEXEC);
    assert(load(3, true, 4, APP_DRAM_SIZE + 1, &unused, &sz) == -ENOEXEC);
    protected_arena_release((uint8_t *)a + APP_IRAM_SIZE);
    assert(load(1, true, 4, 4, &unused, &sz) == -EBUSY);
    memset((uint8_t *)a + APP_IRAM_SIZE, 0xa5, APP_IRAM_SIZE);
    memset((void *)(uintptr_t)((uintptr_t)protected_data + APP_DRAM_SIZE), 0xa5, APP_DRAM_SIZE);
    protected_arena_release(a);
    assert(*(uint32_t *)b == 0x12345678 && *(uint32_t *)c == 0x12345678);
    assert(*(uint32_t *)((uint8_t *)a + APP_IRAM_SIZE) == 0);
    assert(*(uint32_t *)(uintptr_t)((uintptr_t)protected_data + APP_DRAM_SIZE) == 0);
    protected_arena_release(b); protected_arena_release(c);
    assert(load(0, true, iram_len - PROC_WORLD1_VECTOR_SIZE, data_len, &a, &sz) == 0);
    assert(sz == APP_ARENAS * (APP_IRAM_SIZE + APP_DRAM_SIZE));
    assert(proc_stack_for_arena(0, 4) == (uint8_t *)protected_data + data_len);
    assert(proc_stack_for_arena(1, 4) == NULL && proc_stack_for_arena(0, 0) == NULL);
    assert(*(uint32_t *)protected_data == 0xaabbccdd);
    memset((uint8_t *)protected_data + data_len, 0xa5, APP_ARENAS * PROC_USER_STACK);
    protected_arena_release(a);
    for (size_t i = 0; i < protected_len; i++) assert(((uint8_t *)protected_data)[i] == 0);
    assert(load(1, true, APP_IRAM_SIZE * 3 - PROC_WORLD1_VECTOR_SIZE, APP_DRAM_SIZE * 3, &a, &sz) == 0);
    assert(sz == 3 * (APP_IRAM_SIZE + APP_DRAM_SIZE));
    assert(load(0, true, 4, 4, &b, &sz) == 0);
    protected_arena_release(a); protected_arena_release(b);
    assert(app_in_use == 0);
    size_t free_b, total_b, n;
    bool shared;
    assert(load(0, true, 4, 4, &a, &sz) == 0);
    void *dynamic = iram_pool_alloc(20000, 1024, &n);
    assert(dynamic == (uint8_t *)a + APP_IRAM_SIZE && n >= 20000u);
    assert(load(1, true, 4, 4, &b, &sz) == -EBUSY);
    elf_sram_pool_stats(&free_b, &total_b, &shared);
    assert(!shared && total_b == iram_len && free_b == iram_len - APP_IRAM_SIZE - n);
    memset(dynamic, 0x5a, n);
    iram_pool_free(dynamic, n);
    assert(*(uint32_t *)a == 0x12345678);
    assert(*(uint32_t *)dynamic == 0u);
    protected_arena_release(a);
    elf_sram_pool_stats(&free_b, &total_b, &shared);
    assert(free_b == total_b);
    puts("[PASS] ELF SRAM arenas: 1/2/3/4 slots, conflicts, bounds, World 1 vectors/stack and scrubbing");
    return 0;
}
