/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/proc.h>
#include <dyad/mm.h>
#include <dyad/sched.h>
#include <dyad/vfs.h>
#include <dyad/resbal.h>
#include <dyad/rgroup.h>
#include <dyad/flash.h>
#include <dyad/xipfs.h>

extern void cache_sync_range(void *addr, size_t len, int flags);
struct proc_snapshot;

struct elf32_ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version, e_entry, e_phoff, e_shoff, e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};

struct elf32_phdr {
    uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
};

struct elf32_dyn {
    int32_t  d_tag;
    uint32_t d_val;
};

struct elf32_rela {
    uint32_t r_offset;
    uint32_t r_info;
    int32_t  r_addend;
};

struct elf_alloc {
    uint8_t  mode;
    uint8_t  arena;
    uint8_t  slots;
    uint8_t  _pad;
    void    *entry;
    void    *exec_base;  /* I-bus executable address */
    void    *exec_dbus;  /* D-bus writable alias (PSRAM only) */
    void    *exec_owner; /* allocation base, possibly an adopted ELF buffer */
    size_t   exec_size;
    void    *data_base;  /* D-bus read/write address */
    size_t   data_size;
};

#define PT_LOAD    1u
#define PT_DYNAMIC 2u
#define PF_X       1u
#define PF_W       2u
#define EM_XTENSA  94u

#define DT_NULL    0
#define DT_RELA    7
#define DT_RELASZ  8
#define DT_RELAENT 9

#define R_XTENSA_RELATIVE 5u
#define PIE_MAX_RELAS     65536u

#ifndef HOST_TEST
#include "app_digests.h"
extern int sha256_digest(const void *buf, size_t size, uint8_t digest[32]);
extern bool sb_verify_with_efuse(const void *data, size_t len, const void *sig_sector);
extern bool sb_verify_with_digest(const void *data, size_t len, const void *sig_sector, const uint8_t key_digest[32], void *scratch);

#define APP_CERT_MAGIC 0x43504144u /* "DAPC" */
#define APP_CERT_VER   1u
#define APP_SIG_MAGIC  0x53415944u /* "DYAS" */
#define APP_SIG_VER    1u
#define APP_SECTOR     4096u

struct dyad_app_cert_hdr {
    uint32_t magic, version, flags, reserved;
    uint8_t  app_key_digest[32];
};

struct dyad_app_sig_footer {
    uint32_t magic, version, elf_len, reserved;
};

static bool app_is_trusted(const void *buf, size_t len, const uint8_t *identity)
{
    uint8_t digest[32];
    if (identity) memcpy(digest, identity, sizeof(digest));
    else if (sha256_digest(buf, len, digest) < 0) return false;
    for (size_t i = 0; i < ARRAY_SIZE(trusted_apps); i++)
        if (!memcmp(trusted_apps[i], digest, sizeof(digest))) return true;
    return false;
}

static bool app_verify_signed_elf(const uint8_t *buf, size_t total_len, size_t *elf_len_out)
{
    if (total_len < APP_SECTOR * 2u + sizeof(struct dyad_app_sig_footer)) return false;
    struct dyad_app_sig_footer ftr;
    memcpy(&ftr, buf + total_len - sizeof(ftr), sizeof(ftr));
    if (ftr.magic != APP_SIG_MAGIC || ftr.version != APP_SIG_VER) return false;
    size_t body_len = total_len - APP_SECTOR - sizeof(ftr);
    if ((body_len % APP_SECTOR) != 0 || ftr.elf_len < sizeof(struct elf32_ehdr) || ftr.elf_len > body_len)
        return false;

    uint8_t *cert = kmalloc(APP_SECTOR * 2u, MEM_INTERNAL | MEM_KERNEL);
    if (!cert) return false;
    bool ok = false;
    int cf = vfs_open("/etc/app_cert.bin", DYAD_O_RDONLY, 0);
    if (cf >= 0) {
        size_t got = 0;
        while (got < APP_SECTOR * 2u) {
            ssize_t n = vfs_read(cf, cert + got, APP_SECTOR * 2u - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        vfs_close(cf);
        if (got == APP_SECTOR * 2u) {
            struct dyad_app_cert_hdr ch;
            memcpy(&ch, cert, sizeof(ch));
            if (ch.magic != APP_CERT_MAGIC || ch.version != APP_CERT_VER) {
                klog_err("elf", "app_cert bad header");
            } else if (!sb_verify_with_efuse(cert, APP_SECTOR, cert + APP_SECTOR)) {
                klog_err("elf", "app_cert sbv2 verify failed");
            } else {
                /* ROM crypto receives only internal buffers, even for PSRAM ELFs. */
                memcpy(cert, buf + body_len, APP_SECTOR);
                if (!sb_verify_with_digest(buf, body_len, cert, ch.app_key_digest, cert + APP_SECTOR))
                    klog_err("elf", "app sbv2 verify failed");
                else {
                    *elf_len_out = ftr.elf_len;
                    ok = true;
                }
            }
        }
    }
    kfree(cert);
    return ok;
}
#endif

static bool is_valid_elf_hdr(const uint8_t *bytes, size_t len, const struct elf32_ehdr **eh_out)
{
    if (!bytes || ((uintptr_t)bytes & 3u) || len < sizeof(struct elf32_ehdr)) return false;
    const struct elf32_ehdr *eh = (const struct elf32_ehdr *)bytes;
    if (eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' || eh->e_ident[2] != 'L' ||
        eh->e_ident[3] != 'F' || eh->e_ident[4] != 1 || eh->e_ident[5] != 1 ||
        eh->e_ident[6] != 1 || eh->e_machine != EM_XTENSA || eh->e_version != 1 ||
        (eh->e_type != 2 && eh->e_type != 3) ||
        eh->e_ehsize != sizeof(*eh) || eh->e_phentsize != sizeof(struct elf32_phdr) ||
        !eh->e_phnum || eh->e_phnum > 32 || (eh->e_phoff & 3u) || eh->e_phoff > len ||
        eh->e_phnum > (len - eh->e_phoff) / sizeof(struct elf32_phdr))
        return false;
    *eh_out = eh;
    return true;
}

static bool seg_has_vaddr(const struct elf32_phdr *ph, uint32_t vaddr, uint32_t size, bool filesz_only)
{
    uint32_t span = filesz_only ? ph->p_filesz : ph->p_memsz;
    return vaddr >= ph->p_vaddr && vaddr - ph->p_vaddr <= span && size <= span - (vaddr - ph->p_vaddr);
}

static const struct elf32_phdr *find_split_pie(const uint8_t *bytes, const struct elf32_ehdr *eh,
                                               size_t len, const struct elf32_phdr **text_out,
                                               const struct elf32_phdr **data_out,
                                               const struct elf32_phdr **dyn_out)
{
    const struct elf32_phdr *text = NULL, *data = NULL, *dyn = NULL;
    for (int i = 0; i < eh->e_phnum; i++) {
        const struct elf32_phdr *ph = (const struct elf32_phdr *)(bytes + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type == PT_DYNAMIC) {
            if (dyn) return NULL;
            dyn = ph;
            continue;
        }
        if (ph->p_type == 3u || ph->p_type == 7u) return NULL; /* INTERP / TLS */
        if (ph->p_type != PT_LOAD) continue;
        if (!ph->p_memsz || ph->p_memsz > PSRAM_MMU_MAX_SIZE ||
            ph->p_align > 65536u || (ph->p_align && (ph->p_align & (ph->p_align - 1u))) ||
            (ph->p_align > 1u && ((ph->p_vaddr ^ ph->p_offset) & (ph->p_align - 1u))) ||
            ph->p_offset < eh->e_phoff + eh->e_phnum * sizeof(struct elf32_phdr) ||
            ph->p_filesz > ph->p_memsz || ph->p_offset > len || ph->p_filesz > len - ph->p_offset ||
            ph->p_memsz > UINT32_MAX - ph->p_vaddr)
            return NULL;
        if (ph->p_flags & PF_X) {
            if (text || ph->p_flags != 5u || ph->p_vaddr != 0x42000000u) return NULL;
            text = ph;
        } else {
            if (data || ph->p_flags != 6u || ph->p_vaddr != 0x3c000000u) return NULL;
            data = ph;
        }
    }
    if (!text || !data || !dyn || !text->p_filesz) return NULL;
    if (text->p_offset < data->p_offset + data->p_filesz &&
        data->p_offset < text->p_offset + text->p_filesz) return NULL;
    if (text->p_vaddr < data->p_vaddr + data->p_memsz && data->p_vaddr < text->p_vaddr + text->p_memsz)
        return NULL;
    if (eh->e_entry < text->p_vaddr || eh->e_entry - text->p_vaddr >= text->p_filesz)
        return NULL;
    *text_out = text;
    *data_out = data;
    *dyn_out = dyn;
    return text;
}

__attribute__((unused))
static bool pie_parse_dyn(const uint8_t *bytes, size_t len,
                          const struct elf32_phdr *text, const struct elf32_phdr *data,
                          const struct elf32_phdr *dyn,
                          uint32_t *rela_va_out, uint32_t *rela_sz_out)
{
    if (!dyn->p_filesz || dyn->p_filesz != dyn->p_memsz || dyn->p_flags != 6u || (dyn->p_filesz % sizeof(struct elf32_dyn)) != 0 ||
        dyn->p_offset > len || dyn->p_filesz > len - dyn->p_offset ||
        (dyn->p_offset & 3u) != 0)
        return false;
    bool in_text = seg_has_vaddr(text, dyn->p_vaddr, dyn->p_filesz, true);
    bool in_data = seg_has_vaddr(data, dyn->p_vaddr, dyn->p_filesz, true);
    if (!in_text && !in_data) return false;
    const struct elf32_phdr *ds = in_data ? data : text;
    if (dyn->p_offset != ds->p_offset + dyn->p_vaddr - ds->p_vaddr) return false;

    uint32_t rela_va = 0, rela_sz = 0, rela_ent = 0;
    unsigned seen = 0;
    uint32_t relacount = UINT32_MAX;
    bool saw_null = false;
    size_t count = dyn->p_filesz / sizeof(struct elf32_dyn);
    for (size_t i = 0; i < count; i++) {
        struct elf32_dyn d;
        memcpy(&d, bytes + dyn->p_offset + i * sizeof(d), sizeof(d));
        if (d.d_tag == DT_NULL) { saw_null = true; break; }
        switch (d.d_tag) {
        case DT_RELA: if (seen & 1u) return false; seen |= 1u; rela_va = d.d_val; break;
        case DT_RELASZ: if (seen & 2u) return false; seen |= 2u; rela_sz = d.d_val; break;
        case DT_RELAENT: if (seen & 4u) return false; seen |= 4u; rela_ent = d.d_val; break;
        case 0x6ffffff9: if (seen & 8u) return false; seen |= 8u; relacount = d.d_val; break;
        case 0x6ffffffb: if (d.d_val & ~0x08000000u) return false; break; /* FLAGS_1: PIE */
        case 3: case 21: case 0x70000000: case 0x70000001: break; /* GOT, DEBUG, Xtensa metadata */
        default: return false; /* No interpreter, dependencies, symbol lookup or TLS. */
        }
    }
    if (!saw_null) return false;
    if (!(seen & 7u)) {
        if (seen & 8u) return false;
        *rela_va_out = 0;
        *rela_sz_out = 0;
        return true;
    }
    if ((seen & 7u) != 7u || (relacount != UINT32_MAX && relacount != rela_sz / sizeof(struct elf32_rela)) ||
        rela_ent != sizeof(struct elf32_rela) || (rela_sz % sizeof(struct elf32_rela)) != 0 ||
        rela_sz / sizeof(struct elf32_rela) > PIE_MAX_RELAS || (rela_va & 3u) != 0)
        return false;
    if (!seg_has_vaddr(text, rela_va, rela_sz, true) &&
        !seg_has_vaddr(data, rela_va, rela_sz, true))
        return false;
    *rela_va_out = rela_va;
    *rela_sz_out = rela_sz;
    return true;
}

static uint32_t exec_read_u32(const uint8_t *base, size_t off)
{
    uint32_t v;
    memcpy(&v, base + off, sizeof(v));
    return v;
}

static void exec_write_u32(uint8_t *base, size_t off, uint32_t v, bool word_only)
{
    if (word_only) {
        *(volatile uint32_t *)(uintptr_t)(base + off) = v;
    } else {
        memcpy(base + off, &v, sizeof(v));
    }
}

#if !defined(HOST_TEST) || defined(DYAD_ELF_ARENA_TEST)
static void exec_copy_to(uint8_t *dst, const uint8_t *src, size_t n, bool word_only)
{
    if (!word_only) {
        memcpy(dst, src, n);
        return;
    }
    volatile uint32_t *dw = (volatile uint32_t *)(uintptr_t)dst;
    for (size_t off = 0; off < n; off += 4u) {
        uint32_t word = 0;
        size_t take = MIN(4u, n - off);
        for (size_t j = 0; j < take; j++) word |= (uint32_t)src[off + j] << (8u * j);
        dw[off / 4u] = word;
    }
}
#endif

/*
 * Relocate a split-bus Xtensa PIE image whose RX segment was copied into
 * [text_dst, text_dst + text->p_memsz) (executing at text_ibus) and whose RW
 * segment was copied into [data_dst, data_dst + data->p_memsz) (addressed at
 * data_vbase). Only R_XTENSA_RELATIVE with in-place pointers is accepted.
 */
__attribute__((unused))
static int pie_relocate_into(const uint8_t *bytes,
                             const struct elf32_phdr *text, const struct elf32_phdr *data,
                             uint32_t rela_va, uint32_t rela_sz,
                             uint8_t *text_dst, bool text_word_only, uintptr_t text_ibus,
                             uint8_t *data_dst, uintptr_t data_vbase)
{
    if (!rela_sz) return 0;
    size_t rela_file_off = seg_has_vaddr(text, rela_va, rela_sz, true)
        ? (size_t)text->p_offset + (size_t)(rela_va - text->p_vaddr)
        : (size_t)data->p_offset + (size_t)(rela_va - data->p_vaddr);
    size_t nrelas = rela_sz / sizeof(struct elf32_rela);
    uint32_t previous = 0;
    for (size_t i = 0; i < nrelas; i++) {
        struct elf32_rela rel;
        memcpy(&rel, bytes + rela_file_off + i * sizeof(rel), sizeof(rel));
        if (rel.r_info != R_XTENSA_RELATIVE || rel.r_addend != 0 || (rel.r_offset & 3u) != 0 || rel.r_offset <= previous)
            return -ENOEXEC;
        previous = rel.r_offset;

        bool in_text = seg_has_vaddr(text, rel.r_offset, 4u, true);
        bool in_data = seg_has_vaddr(data, rel.r_offset, 4u, true);
        if (!in_text && !in_data) return -ENOEXEC;

        const struct elf32_phdr *target = in_text ? text : data;
        size_t off = rel.r_offset - target->p_vaddr;
        size_t source_off = target->p_offset + off;
        /* Relocations must not overwrite the table, even for in-place loading. */
        if (source_off < rela_file_off + rela_sz && rela_file_off < source_off + 4u) return -ENOEXEC;
        uint32_t val = exec_read_u32(bytes, source_off);

        uint32_t patched;
        if (val >= text->p_vaddr && val - text->p_vaddr <= text->p_memsz) {
            patched = (uint32_t)(text_ibus + (val - text->p_vaddr));
        } else if (val >= data->p_vaddr && val - data->p_vaddr <= data->p_memsz) {
            patched = (uint32_t)(data_vbase + (val - data->p_vaddr));
        } else {
            return -ENOEXEC;
        }

        if (in_text) exec_write_u32(text_dst, off, patched, text_word_only);
        else exec_write_u32(data_dst, off, patched, false);
    }
    return 0;
}

#if !defined(HOST_TEST) || defined(DYAD_ELF_ARENA_TEST)
/* 256-byte allocation units; World 1 arenas and dynamic code share one lock. */
#define IRAM_UNIT 256u
#define IRAM_UNITS (APP_IRAM_POOL_SIZE / IRAM_UNIT)
static spinlock_t arena_lock = SPINLOCK_INIT;
static uint32_t app_in_use;
#ifndef HOST_TEST
static struct elf_alloc *xip_leases[CONFIG_MAX_PROCS];
#endif
static uint8_t app_span[APP_ARENAS];
static bool shared_sram;
static uint32_t iram_used[IRAM_UNITS / 32u];

static uint32_t arena_mask(unsigned arena, unsigned slots)
{
    return ((1u << slots) - 1u) << arena;
}

static bool iram_unit_busy(unsigned i)
{
    return (iram_used[i / 32u] & BIT(i % 32u)) ||
           (app_in_use & BIT(i / (APP_IRAM_SIZE / IRAM_UNIT)));
}

static bool iram_blocks_overlap_locked(uint32_t off, uint32_t size)
{
    for (unsigned i = off / IRAM_UNIT; i < (off + size) / IRAM_UNIT; i++)
        if (iram_used[i / 32u] & BIT(i % 32u)) return true;
    return false;
}

static void *iram_pool_alloc(size_t size, size_t align, size_t *alloc_size_out)
{
    if (!size || size > APP_IRAM_POOL_SIZE || align > APP_IRAM_POOL_SIZE) return NULL;
#ifndef HOST_TEST
    if (shared_sram) {
        void *d = kmemalign(MAX(align, 32u), ALIGN_UP(size, 32u), MEM_INTERNAL | MEM_IRAM | MEM_ZERO);
        if (!d) return NULL;
        *alloc_size_out = ALIGN_UP(size, 32u);
        return (void *)((uintptr_t)d + APP_SRAM_I_D_OFFSET);
    }
#endif
    unsigned need = ALIGN_UP(size, IRAM_UNIT) / IRAM_UNIT;
    unsigned step = MAX(align, IRAM_UNIT) / IRAM_UNIT;
    uint32_t irq = spin_lock_irqsave(&arena_lock);
    for (unsigned start = 0; start + need <= IRAM_UNITS; start += step) {
        unsigned i = 0;
        while (i < need && !iram_unit_busy(start + i)) i++;
        if (i != need) continue;
        for (i = start; i < start + need; i++) iram_used[i / 32u] |= BIT(i % 32u);
        spin_unlock_irqrestore(&arena_lock, irq);
        *alloc_size_out = need * IRAM_UNIT;
        return (void *)(uintptr_t)(APP_IRAM + start * IRAM_UNIT);
    }
    spin_unlock_irqrestore(&arena_lock, irq);
    return NULL;
}

static XIP_TEXT void iram_pool_free(void *addr, size_t size)
{
    uintptr_t a = (uintptr_t)addr;
    if (a < APP_IRAM || a - APP_IRAM >= APP_IRAM_POOL_SIZE || size > APP_IRAM_POOL_SIZE - (a - APP_IRAM)) return;
    volatile uint32_t *w = addr;
    for (size_t i = 0; i < size / 4u; i++) w[i] = 0;
    memw();
#ifndef HOST_TEST
    if (shared_sram) { kfree((void *)(a - APP_SRAM_I_D_OFFSET)); return; }
#endif
    unsigned start = (a - APP_IRAM) / IRAM_UNIT;
    uint32_t irq = spin_lock_irqsave(&arena_lock);
    for (unsigned i = start; i < start + size / IRAM_UNIT; i++) iram_used[i / 32u] &= ~BIT(i % 32u);
    spin_unlock_irqrestore(&arena_lock, irq);
}

/* Called once at boot, before any executable or secondary CPU exists. */
void elf_sram_pool_lockout(bool locked) { shared_sram = locked; }

XIP_TEXT void elf_sram_pool_stats(size_t *free_out, size_t *total_out, bool *reclaimed_out)
{
    size_t free_b = 0, total_b = APP_IRAM_POOL_SIZE;
#ifndef HOST_TEST
    if (shared_sram) {
        free_b = heap_free_bytes(MEM_IRAM);
        total_b = heap_total_bytes(MEM_IRAM);
    } else
#endif
    {
        uint32_t irq = spin_lock_irqsave(&arena_lock);
        for (unsigned i = 0; i < IRAM_UNITS; i++)
            if (!iram_unit_busy(i)) free_b += IRAM_UNIT;
        spin_unlock_irqrestore(&arena_lock, irq);
    }
    if (free_out) *free_out = free_b;
    if (total_out) *total_out = total_b;
    if (reclaimed_out) *reclaimed_out = shared_sram;
}
#else
void elf_sram_pool_lockout(bool locked) { (void)locked; }
XIP_TEXT void elf_sram_pool_stats(size_t *free_out, size_t *total_out, bool *reclaimed_out)
{
    if (free_out) *free_out = 0;
    if (total_out) *total_out = 0;
    if (reclaimed_out) *reclaimed_out = false;
}
#endif

size_t elf_xip_ram_used(void)
{
#ifndef HOST_TEST
    uint32_t irq = spin_lock_irqsave(&arena_lock);
    size_t used = 0;
    for (unsigned i = 0; i < CONFIG_MAX_PROCS; i++) if (xip_leases[i]) used += xip_leases[i]->data_size;
    spin_unlock_irqrestore(&arena_lock, irq);
    return used;
#else
    return 0;
#endif
}

#ifndef DYAD_ELF_ARENA_TEST
#ifndef HOST_TEST
/* Prefer latency-sensitive images in SRAM only while the scheduler and kernel
 * retain their internal-memory reserve. These are placement preferences, not ABI limits. */
static bool elf_internal_headroom(size_t bytes)
{
    struct mm_zone_info z;
    if (mm_zone_get_info(ZONE_INTERNAL, &z) < 0) return false;
    size_t reserve = z.watermark_high + CONFIG_PROC_STACK_DEF;
    return z.free_bytes > reserve && bytes <= z.free_bytes - reserve;
}

static uint8_t *elf_alloc_data(size_t align, size_t size)
{
    uint8_t *p = NULL;
    if (size <= 4096u && elf_internal_headroom(size))
        p = kmemalign(align, size, MEM_INTERNAL | MEM_ZERO);
    if (!p) p = kmemalign(align, size, MEM_PSRAM | MEM_ZERO);
    if (!p) p = kmemalign(align, size, MEM_INTERNAL | MEM_ZERO);
    return p;
}
#endif

static XIP_TEXT int elf_load_split_pie_alloc(const uint8_t *bytes, size_t len,
                                             const struct elf32_ehdr *eh,
                                             const struct elf32_phdr *text,
                                             const struct elf32_phdr *data,
                                             const struct elf32_phdr *dyn,
                                             bool protected,
                                             struct elf_alloc **alloc_out, void *adopt)
{
    (void)adopt;
    if (protected) return -ENOEXEC; /* World 1 requires fixed PMS-aligned SRAM arenas. */
    uint32_t rela_va = 0, rela_sz = 0;
    if (!pie_parse_dyn(bytes, len, text, data, dyn, &rela_va, &rela_sz)) return -ENOEXEC;

    size_t text_span = ALIGN_UP(text->p_memsz, 32u);
    size_t data_span = data->p_memsz ? ALIGN_UP(data->p_memsz, 32u) : 32u;
    struct elf_alloc *al = kmalloc(sizeof(*al), MEM_INTERNAL | MEM_ZERO);
    if (!al) return -ENOMEM;

#if defined(HOST_TEST) && !defined(DYAD_ELF_ARENA_TEST)
    (void)text_span; (void)data_span;
    uint8_t *text_buf = kmalloc(ALIGN_UP(text->p_memsz, 32u), MEM_INTERNAL | MEM_ZERO);
    uint8_t *data_buf = kmalloc(ALIGN_UP(data->p_memsz ? data->p_memsz : 32u, 32u), MEM_INTERNAL | MEM_ZERO);
    if (!text_buf || !data_buf) { kfree(text_buf); kfree(data_buf); kfree(al); return -ENOMEM; }
    if (text->p_filesz) memcpy(text_buf, bytes + text->p_offset, text->p_filesz);
    if (data->p_filesz) memcpy(data_buf, bytes + data->p_offset, data->p_filesz);
    int rr = pie_relocate_into(bytes, text, data, rela_va, rela_sz,
                               text_buf, false, (uintptr_t)text_buf,
                               data_buf, (uintptr_t)data_buf);
    if (rr < 0) { kfree(text_buf); kfree(data_buf); kfree(al); return rr; }
    al->mode = EXEC_PSRAM_PIE;
    al->exec_base = text_buf;
    al->exec_dbus = text_buf;
    al->exec_size = ALIGN_UP(text->p_memsz, 32u);
    al->data_base = data_buf;
    al->data_size = ALIGN_UP(data->p_memsz ? data->p_memsz : 32u, 32u);
    al->entry = text_buf + (eh->e_entry - text->p_vaddr);
    *alloc_out = al;
    return 0;
#else
    uint8_t *text_dbus = NULL;
    bool adopted = false;
    void *text_ibus = NULL;
    uint8_t *data_buf = NULL;
    bool word_only = false;
    size_t got_text_sz = text_span;
    uint8_t mode = EXEC_NONE;

#ifndef HOST_TEST
    size_t pool_free = 0;
    elf_sram_pool_stats(&pool_free, NULL, NULL);
    if (text_span <= pool_free / 2u && elf_internal_headroom(shared_sram ? text_span : 0u)) {
        text_ibus = iram_pool_alloc(text->p_memsz, MAX(text->p_align, 32u), &got_text_sz);
        if (text_ibus) {
            data_buf = elf_alloc_data(MAX(data->p_align, 32u), data_span);
            if (data_buf) {
                text_dbus = text_ibus;
                word_only = true;
                mode = EXEC_SRAM_PIE;
            } else {
                iram_pool_free(text_ibus, got_text_sz);
                text_ibus = NULL;
                got_text_sz = text_span;
            }
        }
    }
    if (!text_dbus && psram_exec_available()) {
        /* Adopt a large, text-dominated staging buffer rather than allocating a second code image. */
        if (adopt == bytes && text->p_filesz == text->p_memsz && text->p_filesz >= len - len / 4u &&
            text->p_filesz > APP_IRAM_SIZE && !(((uintptr_t)bytes + text->p_offset) & (MAX(text->p_align, 32u) - 1u))) {
            text_ibus = psram_data_to_exec(bytes + text->p_offset);
            if (text_ibus && kalloc_size(adopt) >= text->p_offset + text->p_filesz) {
                text_dbus = (uint8_t *)adopt + text->p_offset;
                adopted = true;
                got_text_sz = text->p_memsz;
            }
        }
        if (!text_dbus) text_dbus = psram_alloc_exec(text_span, MAX(text->p_align, 32u), &text_ibus);
        if (text_dbus) {
            data_buf = elf_alloc_data(MAX(data->p_align, 32u), data_span);
            if (data_buf) {
                mode = EXEC_PSRAM_PIE;
            } else {
                if (!adopted) psram_free_exec(text_dbus);
                adopted = false;
                text_dbus = NULL;
                text_ibus = NULL;
            }
        }
    }
#endif

    if (!text_dbus) {
        size_t sram_got = 0;
        text_ibus = iram_pool_alloc(text->p_memsz, MAX(text->p_align, 32u), &sram_got);
        if (!text_ibus) { kfree(al); return -ENOMEM; }
        data_buf = elf_alloc_data(MAX(data->p_align, 32u), data_span);
        if (!data_buf) { iram_pool_free(text_ibus, sram_got); kfree(al); return -ENOMEM; }
        text_dbus = (uint8_t *)text_ibus;
        got_text_sz = sram_got;
        word_only = true;
        mode = EXEC_SRAM_PIE;
    }

    if (word_only) {
        volatile uint32_t *w = (volatile uint32_t *)text_dbus;
        for (size_t i = 0; i < got_text_sz / 4u; i++) w[i] = 0;
    }
    if (!adopted && text->p_filesz) exec_copy_to(text_dbus, bytes + text->p_offset, text->p_filesz, word_only);
    if (data->p_filesz) memcpy(data_buf, bytes + data->p_offset, data->p_filesz);

    int rr = pie_relocate_into(bytes, text, data, rela_va, rela_sz,
                               text_dbus, word_only, (uintptr_t)text_ibus,
                               data_buf, (uintptr_t)data_buf);
    if (rr < 0) {
#ifndef HOST_TEST
        if (mode == EXEC_PSRAM_PIE) { if (!adopted) psram_free_exec(text_dbus); }
        else
#endif
            iram_pool_free(text_ibus, got_text_sz);
        kfree(data_buf);
        kfree(al);
        return rr;
    }

#ifndef HOST_TEST
    if (mode == EXEC_PSRAM_PIE) {
        if (adopted) psram_account_exec(adopt);
        psram_sync_exec(text_dbus, got_text_sz);
        if (psram_data_to_exec(data_buf)) cache_sync_range(data_buf, data_span, DYAD_CACHE_WB_D);
    }
    __asm__ volatile("memw; isync" ::: "memory");
#else
    memw();
#endif

    al->mode = mode;
    al->exec_base = text_ibus;
    al->exec_dbus = (mode == EXEC_PSRAM_PIE) ? text_dbus : NULL;
    al->exec_owner = mode == EXEC_PSRAM_PIE ? (adopted ? adopt : text_dbus) : NULL;
    al->exec_size = got_text_sz;
    al->data_base = data_buf;
    al->data_size = data_span;
    al->entry = (uint8_t *)text_ibus + (eh->e_entry - text->p_vaddr);
    *alloc_out = al;
    return 0;
#endif
}
#endif /* !DYAD_ELF_ARENA_TEST */

/* The file pointer must originate from xipfs, not arbitrary mutable storage.
 * RX and R segments must exactly match the authenticated flash mapping.
 * A stateful image leases its linked SRAM range; immutable images share code
 * concurrently and consume only per-process metadata and stacks. */
static __attribute__((unused)) XIP_TEXT int elf_validate_flash(const uint8_t *bytes, size_t len, uintptr_t mapped, size_t reserved,
                                      const struct elf32_ehdr **header, const struct elf32_phdr **rx_out,
                                      const struct elf32_phdr **rw_out)
{
    if ((mapped & 31u) || mapped < 0x3cb00000u || mapped >= 0x3cbc0000u || len > 0x3cbc0000u - mapped) return -ENOEXEC;
    const struct elf32_ehdr *eh;
    if (!is_valid_elf_hdr(bytes, len, &eh) || eh->e_type != 2) return -ENOEXEC;
    const struct elf32_phdr *text = NULL, *ro = NULL, *data = NULL;
    for (unsigned i = 0; i < eh->e_phnum; i++) {
        const struct elf32_phdr *p = (const void *)(bytes + eh->e_phoff + i * sizeof(*p));
        if (p->p_type != PT_LOAD || !p->p_memsz || p->p_filesz > p->p_memsz ||
            p->p_offset < eh->e_phoff + eh->e_phnum * sizeof(*p) ||
            p->p_offset > len || p->p_filesz > len - p->p_offset ||
            p->p_align != 32u || ((p->p_offset | p->p_vaddr) & 31u))
            return -ENOEXEC;
        if (p->p_flags == 5u || p->p_flags == 4u) {
            bool rx = p->p_flags == 5u;
            const struct elf32_phdr **slot = rx ? &text : &ro;
            if (*slot || p->p_memsz != p->p_filesz ||
                p->p_vaddr != mapped + p->p_offset + (rx ? XIP_FLASH_ALIAS : 0u))
                return -ENOEXEC;
            *slot = p;
        } else if (p->p_flags == 6u) {
            if (data || p->p_vaddr < APP_XIP_DRAM_BASE || reserved > APP_XIP_DRAM_SIZE || reserved % APP_XIP_ALIGN ||
                p->p_vaddr - APP_XIP_DRAM_BASE >= reserved || p->p_memsz > reserved - (p->p_vaddr - APP_XIP_DRAM_BASE))
                return -ENOEXEC;
            data = p;
        } else return -ENOEXEC;
        for (unsigned j = 0; j < i; j++) {
            const struct elf32_phdr *q = (const void *)(bytes + eh->e_phoff + j * sizeof(*q));
            if (p->p_filesz && q->p_filesz && p->p_offset < q->p_offset + q->p_filesz &&
                q->p_offset < p->p_offset + p->p_filesz) return -ENOEXEC;
        }
    }
    if (!text || !seg_has_vaddr(text, eh->e_entry, 1, true)) return -ENOEXEC;
    *header = eh;
    *rx_out = text;
    *rw_out = data;
    return 0;
}

#ifndef HOST_TEST
static XIP_TEXT int elf_load_flash(const uint8_t *bytes, size_t len, bool protected, struct elf_alloc **out)
{
    if (protected) return -EOPNOTSUPP;
    const struct elf32_ehdr *eh;
    const struct elf32_phdr *text, *data;
    int ret = elf_validate_flash(bytes, len, (uintptr_t)bytes, xipfs_ram_reserved(), &eh, &text, &data);
    if (ret < 0) return ret;
    struct elf_alloc *al = kzalloc(sizeof(*al), MEM_INTERNAL);
    if (!al) return -ENOMEM;
    if (data) {
        al->data_base = (void *)(uintptr_t)data->p_vaddr;
        al->data_size = ALIGN_UP(data->p_memsz, APP_XIP_ALIGN);
        uintptr_t lo = (uintptr_t)al->data_base, hi = lo + al->data_size;
        uint32_t irq = spin_lock_irqsave(&arena_lock);
        unsigned slot = CONFIG_MAX_PROCS;
        for (unsigned i = 0; i < CONFIG_MAX_PROCS; i++) {
            struct elf_alloc *prior = xip_leases[i];
            if (!prior) { if (slot == CONFIG_MAX_PROCS) slot = i; continue; }
            uintptr_t base = (uintptr_t)prior->data_base;
            if (lo < base + prior->data_size && base < hi) {
                spin_unlock_irqrestore(&arena_lock, irq);
                kfree(al);
                return -EBUSY;
            }
        }
        if (slot == CONFIG_MAX_PROCS) {
            spin_unlock_irqrestore(&arena_lock, irq);
            kfree(al);
            return -EAGAIN;
        }
        xip_leases[slot] = al;
        spin_unlock_irqrestore(&arena_lock, irq);
        memset(al->data_base, 0, al->data_size);
        memcpy(al->data_base, bytes + data->p_offset, data->p_filesz);
    }
    al->mode = EXEC_FLASH_XIP;
    al->entry = (void *)(uintptr_t)eh->e_entry;
    al->exec_base = (void *)(uintptr_t)text->p_vaddr;
    al->exec_size = text->p_memsz;
    *out = al;
    return 0;
}
#endif

#if !defined(HOST_TEST) || defined(DYAD_ELF_ARENA_TEST)
static void protected_arena_release(void *base);
#endif

static XIP_TEXT int elf_load_internal(const void *data, size_t len, void **entry_out,
                                      void **base_out, size_t *size_out, bool protected,
                                      struct elf_alloc **alloc_out, void *adopt, const uint8_t *identity)
{
    (void)identity;
    (void)adopt;
    if (alloc_out) *alloc_out = NULL;
#ifdef HOST_TEST
    (void)protected;
#endif
    if (!data || ((uintptr_t)data & 3u) || !entry_out || !base_out || !size_out || len < sizeof(struct elf32_ehdr))
        return -ENOEXEC;
#ifndef HOST_TEST
    size_t stripped_len = len;
    bool trusted = app_is_trusted(data, len, identity);
    if (!trusted && app_verify_signed_elf((const uint8_t *)data, len, &stripped_len)) {
        trusted = true;
        len = stripped_len;
    }
#if !CONFIG_ALLOW_UNSIGNED_APPS
    if (flash_secure_boot_enabled() && !trusted) return -EACCES;
#else
    if (flash_secure_boot_enabled() && !trusted)
        klog_warn("elf", "allowing unverified ELF (CONFIG_ALLOW_UNSIGNED_APPS=1)");
#endif
#endif
    const uint8_t *bytes = data;
    const struct elf32_ehdr *eh = NULL;
    if (!is_valid_elf_hdr(bytes, len, &eh)) return -ENOEXEC;

    const struct elf32_phdr *pie_text = NULL, *pie_data = NULL, *pie_dyn = NULL;
    if (find_split_pie(bytes, eh, len, &pie_text, &pie_data, &pie_dyn)) {
#ifdef DYAD_ELF_ARENA_TEST
        return -EOPNOTSUPP;
#else
        if (!alloc_out) return -EOPNOTSUPP; /* Split allocations require an ownership handle. */
        struct elf_alloc *al = NULL;
        int r = elf_load_split_pie_alloc(bytes, len, eh, pie_text, pie_data, pie_dyn, protected, &al, adopt);
        if (r < 0) return r;
        *entry_out = al->entry;
        *base_out = al->exec_base;
        *size_out = al->exec_size + al->data_size;
        if (alloc_out) *alloc_out = al;
        return 0;
#endif
    }

    if (!protected || eh->e_type != 2) return -ENOEXEC;
    for (int i = 0; i < eh->e_phnum; i++) {
        const struct elf32_phdr *ph = (const struct elf32_phdr *)(bytes + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type == PT_DYNAMIC || ph->p_type == 3u || ph->p_type == 7u) return -ENOEXEC;
    }

    uint32_t lo = UINT32_MAX, hi = 0;
    bool executable_entry = false;
    for (int i = 0; i < eh->e_phnum; i++) {
        const struct elf32_phdr *ph = (const struct elf32_phdr *)(bytes + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD) continue;
        if (ph->p_filesz > ph->p_memsz || ph->p_offset > len || ph->p_filesz > len - ph->p_offset ||
            ph->p_memsz > UINT32_MAX - ph->p_vaddr) return -ENOEXEC;
        if (!ph->p_memsz) continue;
        if (ph->p_vaddr < lo) lo = ph->p_vaddr;
        if (ph->p_vaddr + ph->p_memsz > hi) hi = ph->p_vaddr + ph->p_memsz;
        if ((ph->p_flags & PF_X) && eh->e_entry >= ph->p_vaddr && eh->e_entry - ph->p_vaddr < ph->p_filesz)
            executable_entry = true;
    }
    if (hi <= lo || hi - lo > UINT32_MAX - 64u || !executable_entry) return -ENOEXEC;

#if !defined(HOST_TEST) || defined(DYAD_ELF_ARENA_TEST)
    if (eh->e_entry < APP_IRAM || eh->e_entry - APP_IRAM >= APP_ARENAS * APP_IRAM_SIZE) return -ENOEXEC;
    unsigned arena = (eh->e_entry - APP_IRAM) / APP_IRAM_SIZE;
    uint32_t iram = APP_IRAM + arena * APP_IRAM_SIZE;
    if (!arch_world_available()) return -EOPNOTSUPP;
#ifndef DYAD_ELF_ARENA_TEST
    if (!alloc_out) return -EOPNOTSUPP;
#endif
    uint32_t iram_min = iram + PROC_WORLD1_VECTOR_SIZE;
    uint32_t dram = (uintptr_t)proc_protected_data(arena);
    unsigned slots = 1;
    for (int i = 0; i < eh->e_phnum; i++) {
        const struct elf32_phdr *ph = (const struct elf32_phdr *)(bytes + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD || !ph->p_memsz) continue;
        uint32_t base = (ph->p_flags & PF_X) ? iram_min : dram;
        uint32_t unit = (ph->p_flags & PF_X) ? APP_IRAM_SIZE : APP_DRAM_SIZE;
        uint32_t cap = (APP_ARENAS - arena) * unit - ((ph->p_flags & PF_X) ? iram_min - iram : 0);
        if ((ph->p_flags & 3u) == 3u || ((ph->p_flags & PF_X) && (ph->p_vaddr & 3u)) || ph->p_vaddr < base || ph->p_vaddr - base >= cap ||
            ph->p_memsz > cap - (ph->p_vaddr - base)) return -ENOEXEC;
        uint32_t end = ph->p_vaddr + ph->p_memsz - ((ph->p_flags & PF_X) ? iram : dram);
        slots = MAX(slots, (end + unit - 1u) / unit);
        for (int j = 0; j < i; j++) {
            const struct elf32_phdr *prior = (const struct elf32_phdr *)(bytes + eh->e_phoff + (size_t)j * eh->e_phentsize);
            if (prior->p_type != PT_LOAD || !prior->p_memsz) continue;
            if (prior->p_vaddr < ph->p_vaddr + ph->p_memsz &&
                ph->p_vaddr < prior->p_vaddr + prior->p_memsz) return -ENOEXEC;
        }
    }
    uint32_t mask = arena_mask(arena, slots);
    uint32_t irq = spin_lock_irqsave(&arena_lock);
    if (shared_sram || (app_in_use & mask) ||
        iram_blocks_overlap_locked(arena * APP_IRAM_SIZE, slots * APP_IRAM_SIZE)) {
        spin_unlock_irqrestore(&arena_lock, irq);
        return shared_sram ? -EOPNOTSUPP : -EBUSY;
    }
    app_in_use |= mask;
    app_span[arena] = (uint8_t)slots;
    spin_unlock_irqrestore(&arena_lock, irq);

    volatile uint32_t *text = (volatile uint32_t *)(uintptr_t)iram;
    for (size_t i = 0; i < slots * APP_IRAM_SIZE / 4; i++) text[i] = 0;
    memset((void *)(uintptr_t)dram, 0, slots * APP_DRAM_SIZE);
    for (int i = 0; i < eh->e_phnum; i++) {
        const struct elf32_phdr *ph = (const struct elf32_phdr *)(bytes + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD || !ph->p_filesz) continue;
        if (ph->p_flags & PF_X) {
            exec_copy_to((uint8_t *)(uintptr_t)ph->p_vaddr, bytes + ph->p_offset, ph->p_filesz, true);
        } else {
            memcpy((void *)(uintptr_t)ph->p_vaddr, bytes + ph->p_offset, ph->p_filesz);
        }
    }
    arch_world_vectors(arena);
    memw();
#ifndef HOST_TEST
    __asm__ volatile("isync" ::: "memory");
#endif
#if !defined(DYAD_ELF_ARENA_TEST)
    if (alloc_out) {
        struct elf_alloc *al = kmalloc(sizeof(*al), MEM_INTERNAL | MEM_ZERO);
        if (!al) { protected_arena_release((void *)(uintptr_t)iram); return -ENOMEM; }
        {
            al->mode = EXEC_SRAM_ARENA;
            al->arena = (uint8_t)arena;
            al->slots = (uint8_t)slots;
            al->entry = (void *)(uintptr_t)eh->e_entry;
            al->exec_base = (void *)(uintptr_t)iram;
            al->exec_size = slots * APP_IRAM_SIZE;
            al->data_base = (void *)(uintptr_t)dram;
            al->data_size = slots * APP_DRAM_SIZE;
            *alloc_out = al;
        }
    }
#else
    if (alloc_out) *alloc_out = NULL;
#endif
    *entry_out = (void *)(uintptr_t)eh->e_entry;
    *base_out = (void *)(uintptr_t)iram;
    *size_out = slots * (APP_IRAM_SIZE + APP_DRAM_SIZE);
    return 0;
#else
    return -EOPNOTSUPP;
#endif
}

#if !defined(HOST_TEST) || defined(DYAD_ELF_ARENA_TEST)
static void protected_arena_release(void *base)
{
    uintptr_t addr = (uintptr_t)base;
    if (addr >= APP_IRAM && addr - APP_IRAM < APP_ARENAS * APP_IRAM_SIZE && (addr - APP_IRAM) % APP_IRAM_SIZE == 0) {
        unsigned arena = (addr - APP_IRAM) / APP_IRAM_SIZE;
        uint32_t irq = spin_lock_irqsave(&arena_lock);
        unsigned slots = app_span[arena];
        app_span[arena] = 0;
        spin_unlock_irqrestore(&arena_lock, irq);
        if (!slots) return;
        volatile uint32_t *text = (volatile uint32_t *)(uintptr_t)addr;
        for (size_t i = 0; i < slots * APP_IRAM_SIZE / 4; i++) text[i] = 0;
        memset(proc_protected_data(arena), 0, slots * PROC_WORLD1_STRIDE);
        irq = spin_lock_irqsave(&arena_lock);
        app_in_use &= ~arena_mask(arena, slots);
        spin_unlock_irqrestore(&arena_lock, irq);
    }
}
#endif

XIP_TEXT void elf_release_alloc(struct elf_alloc *alloc)
{
    if (!alloc) return;
#if defined(HOST_TEST) && !defined(DYAD_ELF_ARENA_TEST)
    kfree(alloc->exec_base);
    kfree(alloc->data_base);
#else
    switch (alloc->mode) {
#ifndef HOST_TEST
    case EXEC_FLASH_XIP:
        if (alloc->data_base) {
            memset(alloc->data_base, 0, alloc->data_size);
            uint32_t irq = spin_lock_irqsave(&arena_lock);
            for (unsigned i = 0; i < CONFIG_MAX_PROCS; i++) {
                if (xip_leases[i] == alloc) { xip_leases[i] = NULL; break; }
            }
            spin_unlock_irqrestore(&arena_lock, irq);
        }
        break;
#endif
    case EXEC_SRAM_ARENA:
        protected_arena_release(alloc->exec_base);
        break;
    case EXEC_SRAM_PIE:
        iram_pool_free(alloc->exec_base, alloc->exec_size);
        kfree(alloc->data_base);
        break;
    case EXEC_PSRAM_PIE:
#ifndef HOST_TEST
        if (alloc->exec_dbus) {
            memset(alloc->exec_dbus, 0, alloc->exec_size);
            psram_sync_exec(alloc->exec_dbus, alloc->exec_size);
            psram_free_exec(alloc->exec_owner);
        }
#endif
        kfree(alloc->data_base);
        break;
    default:
        break;
    }
#endif
    kfree(alloc);
}

#if !defined(HOST_TEST) || defined(DYAD_ELF_ARENA_TEST)
void *proc_stack_for_arena(unsigned arena, unsigned slots)
{
    return arena < APP_ARENAS && slots && slots <= APP_ARENAS - arena ?
           (uint8_t *)proc_protected_data(arena) + slots * APP_DRAM_SIZE : NULL;
}

void *proc_protected_data(unsigned arena)
{
    return arena < APP_ARENAS ? _protected_data + arena * PROC_WORLD1_STRIDE : NULL;
}
#endif

#ifndef HOST_TEST
static void user_enter(struct proc *p) __noreturn;
static void user_enter(struct proc *p)
{
    uint8_t *top = (uint8_t *)p->user_stack + proc_user_stack_size(p);
    size_t str_bytes = (p->argv_buf && p->argv_len) ? p->argv_len : sizeof(p->name);
    char *str_dst = (char *)top - ALIGN_UP(str_bytes, 16u);
    uint32_t *argv = (uint32_t *)ALIGN_DOWN((uintptr_t)str_dst - 40u, 16u);
    struct proc_frame frame = {0};
    if (p->resume_frame) {
        frame = *p->resume_frame;
        kfree(p->resume_frame);
        p->resume_frame = NULL;
    } else {
        int argc = p->argc;
        if (argc > 0 && p->argv_buf && p->argv_len) {
            memcpy(str_dst, p->argv_buf, p->argv_len);
            size_t off = 0;
            int idx = 0;
            while (idx < argc && idx < 8 && off < p->argv_len) {
                argv[idx++] = (uintptr_t)(str_dst + off);
                off += strnlen(str_dst + off, p->argv_len - off) + 1;
            }
            argv[idx] = 0;
            argc = idx;
        } else {
            strlcpy(str_dst, p->name, sizeof(p->name));
            argv[0] = (uintptr_t)str_dst;
            argv[1] = 0;
            argc = 1;
        }
        frame.word[1] = (uintptr_t)((uint8_t *)argv - 16u);
        frame.word[6] = (uint32_t)argc;
        frame.word[7] = (uintptr_t)argv;
        frame.word[16] = (uintptr_t)(p->entry ? p->entry : p->brk_base);
        frame.word[17] = 0x00050010u;
        frame.word[23] = 1u;
    }
    if (p->protected) {
        p->world_started = false;
        frame.word[16] = (uintptr_t)p->image_base + PROC_WORLD1_PROBE_OFFSET;
        frame.word[17] |= BIT(5);
        arch_irq_save();
        arch_world_prepare(&frame);
    }
    arch_resume_user(&frame);
}
#endif

static void user_proc_trampoline(void *arg)
{
    struct proc *p = arg;
#ifndef HOST_TEST
    if (p->user_stack) user_enter(p);
#endif
    typedef int (*app_entry_t)(int argc, char **argv);
    app_entry_t fn = (app_entry_t)(p->entry ? p->entry : p->brk_base);
    char *argv[9];
    int argc = 0;
    if (p->argc > 0 && p->argv_buf && p->argv_len) {
        size_t off = 0;
        while (argc < p->argc && argc < 8 && off < p->argv_len) {
            argv[argc++] = p->argv_buf + off;
            off += strnlen(p->argv_buf + off, p->argv_len - off) + 1;
        }
    } else {
        argv[argc++] = p->name;
    }
    argv[argc] = NULL;
    int rc = fn ? fn(argc, argv) : -ENOEXEC;
    proc_exit(p, rc);
}

static XIP_TEXT int spawn_image(const char *path, char *const argv[], const struct dyad_spawn_attr *attr,
                                const uint8_t *digest, const void *checkpoint, size_t checkpoint_size,
                                const struct proc_snapshot *snapshot)
{
#ifdef HOST_TEST
    (void)digest;
    (void)snapshot;
#endif
    (void)snapshot;
    if (!path) return -EINVAL;
    bool protected = attr && (attr->flags & DYAD_SPAWN_PROTECTED);
#ifndef HOST_TEST
    if (protected && !arch_world_available()) return -EOPNOTSUPP;
#endif
    if (attr && (attr->flags & DYAD_SPAWN_DETACH)) return -EOPNOTSUPP;
    int fd = vfs_open(path, DYAD_O_RDONLY, 0);
    if (fd < 0) return fd;
    uint8_t identity[32] = {0};
    void *entry = NULL, *base = NULL;
    size_t sz = 0;
    struct elf_alloc *al = NULL;
    int r;
#ifndef HOST_TEST
    const uint8_t *mapped = NULL;
    size_t mapped_len = 0;
    if (xipfs_elf(fd, &mapped, &mapped_len, identity)) {
        vfs_close(fd);
        if (digest && memcmp(digest, identity, sizeof(identity))) return -ENOEXEC;
        r = elf_load_flash(mapped, mapped_len, protected, &al);
        if (r < 0) return r;
        entry = al->entry;
        base = al->exec_base;
        sz = al->exec_size + al->data_size;
    } else
#endif
    {
        struct dyad_stat st;
#ifndef HOST_TEST
        const uint64_t elf_max = psram_available()
            ? MIN((uint64_t)CONFIG_FS_SIZE, (uint64_t)psram_size())
            : 262144ULL;
#else
        const uint64_t elf_max = MIN((uint64_t)CONFIG_FS_SIZE, 262144ULL);
#endif
        if (vfs_fstat(fd, &st) < 0 || st.st_size < sizeof(struct elf32_ehdr) || st.st_size > elf_max) {
            vfs_close(fd);
            return -ENOEXEC;
        }
        uint8_t magic[4] = {0};
        if (vfs_read(fd, magic, sizeof(magic)) != (ssize_t)sizeof(magic) ||
            magic[0] != 0x7f || magic[1] != 'E' || magic[2] != 'L' || magic[3] != 'F') {
            vfs_close(fd);
            return -ENOEXEC;
        }
        if (vfs_lseek(fd, 0, DYAD_SEEK_SET) != 0) {
            vfs_close(fd);
            return -EIO;
        }
        /* Large images need not consume the internal heap used by kernel stacks. */
        uint8_t *buf = st.st_size > APP_IRAM_SIZE ? kmemalign(32u, (size_t)st.st_size, MEM_PSRAM | MEM_KERNEL) : NULL;
        bool external = buf != NULL;
        if (!buf) buf = kmalloc((size_t)st.st_size, MEM_INTERNAL | MEM_KERNEL);
        if (!buf) {
            buf = kmemalign(32u, (size_t)st.st_size, MEM_PSRAM | MEM_KERNEL);
            external = buf != NULL;
        }
        if (!buf) { vfs_close(fd); return -ENOMEM; }
        /* Flash and block drivers may use ROM or DMA that require internal DRAM. */
        uint8_t *scratch = external ? kmalloc(4096u, MEM_INTERNAL | MEM_KERNEL) : NULL;
        if (external && !scratch) { vfs_close(fd); kfree(buf); return -ENOMEM; }
        size_t got_total = 0;
        while (got_total < (size_t)st.st_size) {
            size_t count = (size_t)st.st_size - got_total;
            if (scratch) count = MIN(count, 4096u);
            ssize_t n = vfs_read(fd, scratch ? scratch : buf + got_total, count);
            if (n <= 0 || (size_t)n > count) {
                vfs_close(fd); kfree(scratch); kfree(buf); return -EIO;
            }
            if (scratch) memcpy(buf + got_total, scratch, (size_t)n);
            got_total += (size_t)n;
        }
        kfree(scratch);
        vfs_close(fd);
        ssize_t n = (ssize_t)got_total;

#ifndef HOST_TEST
        if (sha256_digest(buf, (size_t)n, identity) < 0) { kfree(buf); return -EIO; }
        if (digest && memcmp(digest, identity, sizeof(identity))) { kfree(buf); return -ENOEXEC; }
#endif
        r = elf_load_internal(buf, (size_t)n, &entry, &base, &sz, protected, &al, external ? buf : NULL, identity);
        if (!al || al->exec_owner != buf) kfree(buf);
        if (r < 0) return r;

    }

    const char *bname = strrchr(path, '/');
    bname = bname ? bname + 1 : path;
    struct proc *p = proc_alloc(bname, proc_current()->pid);
    if (!p) {
        elf_release_alloc(al);
        return -EAGAIN;
    }
#ifndef HOST_TEST
    size_t image_charge = al && al->mode == EXEC_FLASH_XIP ? al->data_size : al ? (al->exec_owner ? kalloc_size(al->exec_owner) : al->exec_size) +
                         (al->mode == EXEC_SRAM_ARENA ? al->data_size + (protected ? al->slots * PROC_USER_STACK : 0u) : kalloc_size(al->data_base)) : sz;
    if ((p->mem_quota && image_charge > p->mem_quota) || !rgroup_reserve_mem(p->rgroup_id, image_charge)) {
        r = -ENOMEM;
        goto fail;
    }
    p->mem_used = image_charge;
#endif
    if (checkpoint_size) {
        p->checkpoint = kmalloc(checkpoint_size, MEM_INTERNAL);
        if (!p->checkpoint) {
            r = -ENOMEM;
            goto fail;
        }
        memcpy(p->checkpoint, checkpoint, checkpoint_size);
        p->checkpoint_size = checkpoint_size;
    }
    strlcpy(p->exec_path, path, sizeof(p->exec_path));
    memcpy(p->exec_digest, identity, sizeof(p->exec_digest));
    p->argc = 0;
    p->argv_len = 0;
    p->argv_buf = NULL;
    if (argv && argv[0]) {
        char tmp[160];
        size_t off = 0;
        int argc = 0;
        while (argc < 8 && argv[argc] && off < sizeof(tmp)) {
            size_t slen = strnlen(argv[argc], sizeof(tmp) - off - 1);
            if (off + slen + 1 > sizeof(tmp)) break;
            memcpy(tmp + off, argv[argc], slen);
            tmp[off + slen] = '\0';
            off += slen + 1;
            argc++;
        }
        if (argc > 0 && off > 0) {
            p->argv_buf = kmalloc(off, MEM_INTERNAL);
            if (!p->argv_buf) { r = -ENOMEM; goto fail; }
            memcpy(p->argv_buf, tmp, off);
            p->argv_len = (uint16_t)off;
            p->argc = argc;
        }
    }
    p->image_base = base;
    p->image_size = sz;
    p->entry = entry;
    p->elf_alloc = al;
    p->brk_base = NULL;
    if (al) {
        p->exec_mode = al->mode;
        p->exec_base = al->exec_base;
        p->exec_size = al->exec_size;
        p->data_base = al->data_base;
        p->data_size = al->data_size;
        p->arena = al->arena;
        p->arena_slots = al->slots;
    }
#ifndef HOST_TEST
    p->protected = protected;
    if (protected) {
        p->user_stack = proc_stack_for_arena(p->arena, p->arena_slots);
        p->user_stack_size = p->arena_slots * PROC_USER_STACK;
        memset(p->user_stack, 0, p->user_stack_size);
    }
#endif

    struct dyad_thread_attr ta;
    memset(&ta, 0, sizeof(ta));
    ta.stack_size = p->user_stack ? CONFIG_STACK_DEFAULT :
                    (attr && attr->stack_size) ? attr->stack_size : CONFIG_PROC_STACK_DEF;
    ta.prio = (attr && attr->prio) ? attr->prio : DYAD_PRIO_DEFAULT;
    if (protected) ta.cpumask = 1u;
    struct thread *t = thread_create_user(p, bname, user_proc_trampoline, p, &ta);
    if (t) return p->pid;
    r = -ENOMEM;
fail:
    if (p->argv_buf) kfree(p->argv_buf);
    if (p->resume_frame) kfree(p->resume_frame);
    if (p->checkpoint) kfree(p->checkpoint);
    elf_release_alloc(al);
#ifndef HOST_TEST
    if (p->mem_used) rgroup_charge_mem(p->rgroup_id, -(ssize_t)p->mem_used);
#endif
    proc_discard(p);
    return r;
}

int exec_spawn(const char *path, char *const argv[], char *const envp[],
               const struct dyad_spawn_attr *attr)
{
    (void)envp;
    return spawn_image(path, argv, attr, NULL, NULL, 0, NULL);
}
