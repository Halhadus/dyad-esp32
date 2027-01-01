/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "../kernel/sched/elf.c"

uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t f) { (void)f; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { return __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL); }
void cache_sync_range(void *addr, size_t len, int flags) { (void)addr; (void)len; (void)flags; }
bool arch_world_available(void) { return true; }
void arch_world_vectors(unsigned arena) { (void)arena; }

static uint8_t heap_pool[1024u * 1024u] __aligned(32);

static uint8_t *read_file(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    assert(sz > 0);
    uint8_t *buf = aligned_alloc(16, ALIGN_UP((size_t)sz, 16u));
    assert(buf != NULL);
    assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);
    *len_out = (size_t)sz;
    return buf;
}

static void test_synthetic_pie(void)
{
    struct {
        struct elf32_ehdr eh;
        struct elf32_phdr ph[3];
        struct elf32_dyn dyn[5];
        struct elf32_rela rel[2];
        uint32_t data_words[2];
        uint32_t text_words[2];
    } img;
    memset(&img, 0, sizeof(img));
    memcpy(img.eh.e_ident, "\177ELF\1\1\1", 7);
    img.eh.e_type = 2;
    img.eh.e_machine = EM_XTENSA;
    img.eh.e_version = 1;
    img.eh.e_ehsize = sizeof(img.eh);
    img.eh.e_phoff = offsetof(__typeof__(img), ph);
    img.eh.e_phentsize = sizeof(img.ph[0]);
    img.eh.e_phnum = 3;
    img.eh.e_entry = 0x42000000u;

    uint32_t text_off = (uint32_t)offsetof(__typeof__(img), text_words);
    uint32_t data_off = (uint32_t)offsetof(__typeof__(img), dyn);
    uint32_t data_sz = (uint32_t)(sizeof(img.dyn) + sizeof(img.rel) + sizeof(img.data_words));
    uint32_t rel_va = 0x3c000000u + (uint32_t)sizeof(img.dyn);
    uint32_t data_word_va = 0x3c000000u + (uint32_t)(sizeof(img.dyn) + sizeof(img.rel));

    /* Keep text_words in PT_LOAD[0] and dyn+rel+data_words in PT_LOAD[1] cleanly. */
    img.ph[0] = (struct elf32_phdr){ PT_LOAD, text_off, 0x42000000u, 0x42000000u, 8u, 8u, 5u, 4u };
    img.ph[1] = (struct elf32_phdr){ PT_LOAD, data_off, 0x3c000000u, 0x3c000000u, data_sz, data_sz + 64u, 6u, 4u };
    img.ph[2] = (struct elf32_phdr){ PT_DYNAMIC, data_off, 0x3c000000u, 0x3c000000u, sizeof(img.dyn), sizeof(img.dyn), 6u, 4u };

    img.dyn[0] = (struct elf32_dyn){ DT_RELA, rel_va };
    img.dyn[1] = (struct elf32_dyn){ DT_RELASZ, sizeof(img.rel) };
    img.dyn[2] = (struct elf32_dyn){ DT_RELAENT, sizeof(struct elf32_rela) };
    img.dyn[3] = (struct elf32_dyn){ DT_NULL, 0 };

    img.rel[0] = (struct elf32_rela){ data_word_va, R_XTENSA_RELATIVE, 0 };
    img.rel[1] = (struct elf32_rela){ 0x42000004u, R_XTENSA_RELATIVE, 0 };

    img.text_words[0] = 0x004136u;
    img.text_words[1] = data_word_va; /* literal points to data */
    img.data_words[0] = 0x42000000u;  /* fn pointer points to text */
    img.data_words[1] = 0xdeadbeefu;

    void *entry = NULL, *base = NULL;
    size_t sz = 0;
    struct elf_alloc *al = NULL;
    assert(elf_load_internal(&img, sizeof(img), &entry, &base, &sz, true, &al, NULL, NULL) == -ENOEXEC);
    assert(elf_load_internal(&img, sizeof(img), &entry, &base, &sz, false, &al, NULL, NULL) == 0);
    assert(al != NULL && entry == al->exec_base);
    uint32_t patched_lit = 0, patched_fn = 0;
    memcpy(&patched_lit, (uint8_t *)al->exec_base + 4u, 4u);
    uint32_t data_word_off = data_word_va - 0x3c000000u;
    memcpy(&patched_fn, (uint8_t *)al->data_base + data_word_off, 4u);
    assert(patched_lit == (uint32_t)(uintptr_t)((uint8_t *)al->data_base + data_word_off));
    assert(patched_fn == (uint32_t)(uintptr_t)al->exec_base);
    elf_release_alloc(al);
    /* Malformed PIE cannot fall through into the fixed or generic ELF parser. */
    assert(elf_load_internal(&img, sizeof(img), &entry, &base, &sz, false, NULL, NULL, NULL) == -EOPNOTSUPP);
    img.ph[0].p_flags = 7u;
    assert(elf_load_internal(&img, sizeof(img), &entry, &base, &sz, false, &al, NULL, NULL) == -ENOEXEC);
    img.ph[0].p_flags = 5u;
    img.ph[0].p_align = 3u;
    assert(elf_load_internal(&img, sizeof(img), &entry, &base, &sz, false, &al, NULL, NULL) == -ENOEXEC);
    img.ph[0].p_align = 4u;
    img.rel[0].r_info |= 1u << 8;
    assert(elf_load_internal(&img, sizeof(img), &entry, &base, &sz, false, &al, NULL, NULL) == -ENOEXEC);
    img.rel[0].r_info = R_XTENSA_RELATIVE;
    img.dyn[3].d_tag = 1; /* DT_NEEDED is unsupported. */
    assert(elf_load_internal(&img, sizeof(img), &entry, &base, &sz, false, &al, NULL, NULL) == -ENOEXEC);
    puts("[PASS] synthetic split-bus PIE relocation and fail-closed World 1 check");
}

static void test_flash_elf(void)
{
    uint8_t bytes[512] __aligned(32) = {0};
    struct elf32_ehdr *eh = (void *)bytes;
    struct elf32_phdr *ph = (void *)(bytes + sizeof(*eh));
    memcpy(eh->e_ident, "\177ELF\1\1\1", 7);
    eh->e_type = 2; eh->e_machine = EM_XTENSA; eh->e_version = 1;
    eh->e_ehsize = sizeof(*eh); eh->e_phoff = sizeof(*eh);
    eh->e_phentsize = sizeof(*ph); eh->e_phnum = 3;
    uintptr_t base = 0x3cb10000u;
    eh->e_entry = base + XIP_FLASH_ALIAS + 256u;
    ph[0] = (struct elf32_phdr){ PT_LOAD, 256, eh->e_entry, eh->e_entry, 32, 32, 5, 32 };
    ph[1] = (struct elf32_phdr){ PT_LOAD, 288, base + 288u, base + 288u, 32, 32, 4, 32 };
    ph[2] = (struct elf32_phdr){ PT_LOAD, 320, APP_XIP_DRAM_BASE, APP_XIP_DRAM_BASE, 32, 4096, 6, 32 };
    const struct elf32_ehdr *header;
    const struct elf32_phdr *rx, *rw;
    assert(elf_validate_flash(bytes, sizeof(bytes), base, 4096, &header, &rx, &rw) == 0);
    assert(header == eh && rx == ph && rw == ph + 2);
    ph[0].p_flags = 7;
    assert(elf_validate_flash(bytes, sizeof(bytes), base, 4096, &header, &rx, &rw) == -ENOEXEC);
    ph[0].p_flags = 5;
    ph[1].p_vaddr += 32;
    assert(elf_validate_flash(bytes, sizeof(bytes), base, 4096, &header, &rx, &rw) == -ENOEXEC);
    ph[1].p_vaddr -= 32;
    assert(elf_validate_flash(bytes, sizeof(bytes), base, 0, &header, &rx, &rw) == -ENOEXEC);
    assert(elf_validate_flash(bytes, 300, base, 4096, &header, &rx, &rw) == -ENOEXEC);
    assert(elf_validate_flash(bytes, sizeof(bytes), 0x3cbbff00u, 4096, &header, &rx, &rw) == -ENOEXEC);
    ph[2].p_vaddr = APP_XIP_DRAM_BASE + 32;
    ph[2].p_memsz = 20001;
    assert(elf_validate_flash(bytes, sizeof(bytes), base, 20064, &header, &rx, &rw) == 0);
    assert(elf_validate_flash(bytes, sizeof(bytes), base, 20033, &header, &rx, &rw) == -ENOEXEC);
    assert(elf_validate_flash(bytes, sizeof(bytes), base, 20032, &header, &rx, &rw) == -ENOEXEC);
    ph[2].p_vaddr = APP_XIP_DRAM_BASE; ph[2].p_memsz = 4096;
    ph[2].p_offset = 288;
    assert(elf_validate_flash(bytes, sizeof(bytes), base, 4096, &header, &rx, &rw) == -ENOEXEC);
    puts("[PASS] flash XIP ELF validates exact mapped addresses, segment flags, bounds and SRAM lease");
}

int main(void)
{
    heap_init();
    slab_init();
    heap_add_region(heap_pool, sizeof(heap_pool), MEM_INTERNAL);

    test_synthetic_pie();
    test_flash_elf();

    /* Validate each shipped PIE, not just the large relocation stress image. */
    static const char *const apps[] = {
        "hello", "led_demo", "rng_demo", "sensors_pm_demo", "timers_pwm_demo", "comm_demo",
        "fs_demo", "dsp_demo", "region_probe", "smp_bench", "dyad_bench", "dyad_bench_hw",
        "crypto_test", "crypto_ext", "hw_probe", "uio_led", "checkpoint_probe", "arena-large",
        "preempt-a", "preempt-b"
    };
    unsigned checked = 0;
    for (size_t i = 0; i < ARRAY_SIZE(apps); i++) {
        char path[128];
        snprintf(path, sizeof(path), "../build/apps/%s.elf", apps[i]);
        size_t n;
        uint8_t *img = read_file(path, &n);
        if (!img) continue;
        void *entry = NULL, *base = NULL;
        size_t span = 0;
        struct elf_alloc *al = NULL;
        int rc = elf_load_internal(img, n, &entry, &base, &span, false, &al, NULL, NULL);
        if (rc < 0) fprintf(stderr, "Invalid PIE: %s (%d)\n", path, rc);
        assert(rc == 0);
        elf_release_alloc(al);
        free(img);
        checked++;
    }
    printf("[PASS] %u shipped PIE images pass loader relocation checks\n", checked);

    /* 1. Test dynamic split-bus PIE relocation against the real >160 KiB Xtensa big_pie.elf if built */
    size_t len = 0;
    uint8_t *elf = read_file("../build/apps/big_pie.elf", &len);
    if (!elf) {
        puts("[SKIP] big_pie.elf not built; run make sdk to verify target PIE artifact");
        return 0;
    }

    const struct elf32_ehdr *eh = NULL;
    assert(is_valid_elf_hdr(elf, len, &eh));
    const struct elf32_phdr *text = NULL, *data = NULL, *dyn = NULL;
    assert(find_split_pie(elf, eh, len, &text, &data, &dyn) != NULL);
    assert(text->p_memsz > 128u * 1024u);
    assert(data->p_memsz > 16u * 1024u);

    uint32_t rela_va = 0, rela_sz = 0;
    assert(pie_parse_dyn(elf, len, text, data, dyn, &rela_va, &rela_sz));
    assert(rela_sz > 0 && (rela_sz % sizeof(struct elf32_rela)) == 0);

    uint8_t *text_buf = calloc(1, ALIGN_UP(text->p_memsz, 32u));
    uint8_t *data_buf = calloc(1, ALIGN_UP(data->p_memsz, 32u));
    assert(text_buf && data_buf);
    memcpy(text_buf, elf + text->p_offset, text->p_filesz);
    memcpy(data_buf, elf + data->p_offset, data->p_filesz);

    /* Simulate disjoint Harvard I-bus / D-bus PSRAM virtual windows. */
    const uintptr_t sim_ibus = 0x420a0000u;
    const uintptr_t sim_dbus = 0x3c120000u;
    assert(pie_relocate_into(elf, text, data, rela_va, rela_sz,
                             text_buf, false, sim_ibus,
                             data_buf, sim_dbus) == 0);

    /* Verify every relocated word now lands strictly inside sim_ibus or sim_dbus windows. */
    size_t rela_off = seg_has_vaddr(text, rela_va, rela_sz, true)
        ? (size_t)text->p_offset + (size_t)(rela_va - text->p_vaddr)
        : (size_t)data->p_offset + (size_t)(rela_va - data->p_vaddr);
    size_t nrelas = rela_sz / sizeof(struct elf32_rela);
    size_t to_ibus = 0, to_dbus = 0;
    for (size_t i = 0; i < nrelas; i++) {
        struct elf32_rela rel;
        memcpy(&rel, elf + rela_off + i * sizeof(rel), sizeof(rel));
        uint32_t w;
        if (seg_has_vaddr(text, rel.r_offset, 4u, true))
            memcpy(&w, text_buf + (rel.r_offset - text->p_vaddr), 4u);
        else
            memcpy(&w, data_buf + (rel.r_offset - data->p_vaddr), 4u);
        bool in_i = (w >= sim_ibus && w - sim_ibus <= text->p_memsz);
        bool in_d = (w >= sim_dbus && w - sim_dbus <= data->p_memsz);
        assert(in_i || in_d);
        if (in_i) to_ibus++;
        if (in_d) to_dbus++;
    }
    assert(to_ibus > 0 && to_dbus > 0);
    free(text_buf);
    free(data_buf);

    /* 2. Protected World 1 spawn must reject split-bus PIE (fail closed). */
    void *entry = NULL, *base = NULL;
    size_t sz = 0;
    struct elf_alloc *al = NULL;
    assert(elf_load_split_pie_alloc(elf, len, eh, text, data, dyn, true, &al, NULL) == -ENOEXEC);

    /* 3. Tampered relocation entries must be rejected with -ENOEXEC. */
    uint8_t *bad = malloc(len);
    assert(bad != NULL);
    memcpy(bad, elf, len);
    struct elf32_rela r0;
    memcpy(&r0, bad + rela_off, sizeof(r0));
    r0.r_info = 1u; /* wrong relocation type */
    memcpy(bad + rela_off, &r0, sizeof(r0));
    assert(elf_load_internal(bad, len, &entry, &base, &sz, false, &al, NULL, NULL) == -ENOEXEC);

    memcpy(bad, elf, len);
    memcpy(&r0, bad + rela_off, sizeof(r0));
    r0.r_addend = 4; /* unexpected non-zero addend */
    memcpy(bad + rela_off, &r0, sizeof(r0));
    assert(elf_load_internal(bad, len, &entry, &base, &sz, false, &al, NULL, NULL) == -ENOEXEC);

    memcpy(bad, elf, len);
    memcpy(&r0, bad + rela_off, sizeof(r0));
    r0.r_offset += 1u; /* unaligned offset */
    memcpy(bad + rela_off, &r0, sizeof(r0));
    assert(elf_load_internal(bad, len, &entry, &base, &sz, false, &al, NULL, NULL) == -ENOEXEC);
    free(bad);

    /* 4. End-to-end load & release through elf_load_internal/elf_release_alloc */
    assert(elf_load_internal(elf, len, &entry, &base, &sz, false, &al, NULL, NULL) == 0);
    assert(al != NULL && al->exec_size > 128u * 1024u && al->data_size > 16u * 1024u);
    size_t text_sz = (size_t)(text->p_memsz / 1024u);
    size_t data_sz = (size_t)(data->p_memsz / 1024u);
    elf_release_alloc(al);
    free(elf);

    printf("[PASS] split-bus PIE: big_pie.elf (%zu KiB RX, %zu KiB RW), %zu relocs (%zu I-bus, %zu D-bus), fail-closed World 1, tampered reloc rejection\n",
           text_sz, data_sz, nrelas, to_ibus, to_dbus);
    return 0;
}
