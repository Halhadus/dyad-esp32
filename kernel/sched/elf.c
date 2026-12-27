/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/proc.h>
#include <dyad/mm.h>
#include <dyad/sched.h>
#include <dyad/vfs.h>
#include <dyad/resbal.h>
#include <dyad/flash.h>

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

#define PT_LOAD 1u
#define EM_XTENSA 94u

#ifndef HOST_TEST
#include "app_digests.h"
extern int sha256_digest(const void *buf, size_t size, uint8_t digest[32]);
extern bool sb_verify_with_efuse(const void *data, size_t len, const void *sig_sector);
extern bool sb_verify_with_digest(const void *data, size_t len, const void *sig_sector, const uint8_t key_digest[32]);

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

static bool app_is_trusted(const void *buf, size_t len)
{
    uint8_t digest[32];
    if (sha256_digest(buf, len, digest) < 0) return false;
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
            } else if (!sb_verify_with_digest(buf, body_len, buf + body_len, ch.app_key_digest)) {
                klog_err("elf", "app sbv2 verify failed");
            } else {
                *elf_len_out = ftr.elf_len;
                ok = true;
            }
        }
    }
    kfree(cert);
    return ok;
}

static spinlock_t arena_lock = SPINLOCK_INIT;
static uint32_t app_in_use;
#endif

static XIP_TEXT int elf_load_profile(const void *data, size_t len, void **entry_out,
                            void **base_out, size_t *size_out, bool protected)
{
#ifdef HOST_TEST
    (void)protected;
#endif
    if (!data || ((uintptr_t)data & 3u) || !entry_out || !base_out || !size_out || len < sizeof(struct elf32_ehdr)) return -ENOEXEC;
#ifndef HOST_TEST
    size_t stripped_len = len;
    bool trusted = app_is_trusted(data, len);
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
    const struct elf32_ehdr *eh = (const struct elf32_ehdr *)bytes;
    if (eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' || eh->e_ident[2] != 'L' ||
        eh->e_ident[3] != 'F' || eh->e_ident[4] != 1 || eh->e_ident[5] != 1 ||
        eh->e_ident[6] != 1 || eh->e_machine != EM_XTENSA || eh->e_version != 1 ||
        eh->e_type != 2 || eh->e_ehsize != sizeof(*eh) || eh->e_phentsize != sizeof(struct elf32_phdr) ||
        !eh->e_phnum || eh->e_phnum > 32 || (eh->e_phoff & 3u) || eh->e_phoff > len ||
        eh->e_phnum > (len - eh->e_phoff) / sizeof(struct elf32_phdr)) return -ENOEXEC;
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
        if ((ph->p_flags & 1u) && eh->e_entry >= ph->p_vaddr && eh->e_entry - ph->p_vaddr < ph->p_filesz)
            executable_entry = true;
    }
    if (hi <= lo || hi - lo > UINT32_MAX - 64u || !executable_entry) return -ENOEXEC;
#ifndef HOST_TEST
    if (eh->e_entry < APP_IRAM || eh->e_entry - APP_IRAM >= APP_ARENAS * APP_IRAM_SIZE) return -ENOEXEC;
    unsigned arena = (eh->e_entry - APP_IRAM) / APP_IRAM_SIZE;
    uint32_t iram = APP_IRAM + arena * APP_IRAM_SIZE;
    uint32_t iram_min = iram;
    uint32_t dram = APP_DRAM + arena * APP_DRAM_SIZE;
    if (protected) {
        if (!arch_world_available()) return -EOPNOTSUPP;
        iram_min += PROC_WORLD1_VECTOR_SIZE;
        dram = (uintptr_t)proc_protected_data(arena);
    }
    for (int i = 0; i < eh->e_phnum; i++) {
        const struct elf32_phdr *ph = (const struct elf32_phdr *)(bytes + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD || !ph->p_memsz) continue;
        uint32_t base = (ph->p_flags & 1u) ? iram_min : dram;
        uint32_t cap = (ph->p_flags & 1u) ? APP_IRAM_SIZE - (iram_min - iram) : APP_DRAM_SIZE;
        if ((ph->p_flags & 3u) == 3u || ((ph->p_flags & 1u) && (ph->p_vaddr & 3u)) || ph->p_vaddr < base || ph->p_vaddr - base >= cap ||
            ph->p_memsz > cap - (ph->p_vaddr - base)) return -ENOEXEC;
        for (int j = 0; j < i; j++) {
            const struct elf32_phdr *prior = (const struct elf32_phdr *)(bytes + eh->e_phoff + (size_t)j * eh->e_phentsize);
            if (prior->p_type != PT_LOAD || !prior->p_memsz) continue;
            if (prior->p_vaddr < ph->p_vaddr + ph->p_memsz &&
                ph->p_vaddr < prior->p_vaddr + prior->p_memsz) return -ENOEXEC;
        }
    }
    uint32_t irq = spin_lock_irqsave(&arena_lock);
    if (app_in_use & BIT(arena)) {
        spin_unlock_irqrestore(&arena_lock, irq);
        return -EBUSY;
    }
    app_in_use |= BIT(arena);
    spin_unlock_irqrestore(&arena_lock, irq);
    volatile uint32_t *text = (volatile uint32_t *)(uintptr_t)iram;
    for (size_t i = 0; i < APP_IRAM_SIZE / 4; i++) text[i] = 0;
    memset((void *)(uintptr_t)dram, 0, APP_DRAM_SIZE);
    for (int i = 0; i < eh->e_phnum; i++) {
        const struct elf32_phdr *ph = (const struct elf32_phdr *)(bytes + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD || !ph->p_filesz) continue;
        if (ph->p_flags & 1u) {
            volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)ph->p_vaddr;
            for (uint32_t off = 0; off < ph->p_filesz; off += 4) {
                uint32_t word = 0;
                uint32_t count = MIN(4, ph->p_filesz - off);
                for (uint32_t j = 0; j < count; j++) word |= (uint32_t)bytes[ph->p_offset + off + j] << (8 * j);
                dst[off / 4] = word;
            }
        } else {
            memcpy((void *)(uintptr_t)ph->p_vaddr, bytes + ph->p_offset, ph->p_filesz);
        }
    }
    if (protected) arch_world_vectors(arena);
    memw();
    __asm__ volatile("isync" ::: "memory");
    *entry_out = (void *)(uintptr_t)eh->e_entry;
    *base_out = (void *)(uintptr_t)iram;
    *size_out = APP_IRAM_SIZE + APP_DRAM_SIZE;
    return 0;
#else
    size_t span = ALIGN_UP(hi - lo, 64);
    uint8_t *mem = kmalloc(span, MEM_INTERNAL | MEM_ZERO);
    if (!mem) mem = kmalloc(span, MEM_KERNEL | MEM_ZERO);
    if (!mem) return -ENOMEM;

    for (int i = 0; i < eh->e_phnum; i++) {
        const struct elf32_phdr *ph =
            (const struct elf32_phdr *)(bytes + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD || ph->p_filesz == 0) continue;
        if (ph->p_offset > len || ph->p_filesz > len - ph->p_offset) { kfree(mem); return -ENOEXEC; }
        memcpy(mem + (ph->p_vaddr - lo), bytes + ph->p_offset, ph->p_filesz);
    }

    cache_sync_range(mem, span, DYAD_CACHE_WB_D | DYAD_CACHE_INV_I);
    if (entry_out) *entry_out = mem + (eh->e_entry - lo);
    if (base_out) *base_out = mem;
    if (size_out) *size_out = span;
    return 0;
#endif
}

int elf_load_memory(const void *data, size_t len, void **entry_out,
                    void **base_out, size_t *size_out)
{
    return elf_load_profile(data, len, entry_out, base_out, size_out, false);
}

void elf_release(void *base)
{
#ifdef HOST_TEST
    kfree(base);
#else
    uintptr_t addr = (uintptr_t)base;
    if (addr >= APP_IRAM && addr - APP_IRAM < APP_ARENAS * APP_IRAM_SIZE && (addr - APP_IRAM) % APP_IRAM_SIZE == 0) {
        unsigned arena = (addr - APP_IRAM) / APP_IRAM_SIZE;
        volatile uint32_t *text = (volatile uint32_t *)(uintptr_t)addr;
        for (size_t i = 0; i < APP_IRAM_SIZE / 4; i++) text[i] = 0;
        memset((void *)(uintptr_t)(APP_DRAM + arena * APP_DRAM_SIZE), 0, APP_DRAM_SIZE);
        void *pd = proc_protected_data(arena);
        if (pd) memset(pd, 0, APP_DRAM_SIZE);
        void *us = proc_stack_for_arena(arena);
        if (us) memset(us, 0, PROC_USER_STACK);
        uint32_t irq = spin_lock_irqsave(&arena_lock);
        app_in_use &= ~BIT(arena);
        spin_unlock_irqrestore(&arena_lock, irq);
    }
#endif
}

#ifndef HOST_TEST
extern char _user_stack_base[];

void *proc_stack_for_arena(unsigned arena)
{
    return arena < APP_ARENAS ? _user_stack_base + arena * PROC_WORLD1_STRIDE + APP_DRAM_SIZE : NULL;
}

void *proc_protected_data(unsigned arena)
{
    return arena < APP_ARENAS ? _protected_data + arena * PROC_WORLD1_STRIDE : NULL;
}

static void user_enter(struct proc *p) __noreturn;
static void user_enter(struct proc *p)
{
    uint8_t *top = (uint8_t *)p->user_stack + PROC_USER_STACK;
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
        frame.word[16] = (uintptr_t)p->brk_base;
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
    app_entry_t fn = (app_entry_t)p->brk_base;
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
    if (!path) return -EINVAL;
    bool protected = attr && (attr->flags & DYAD_SPAWN_PROTECTED);
    (void)protected;
    if (attr && (attr->flags & DYAD_SPAWN_DETACH)) return -EOPNOTSUPP;
    int fd = vfs_open(path, DYAD_O_RDONLY, 0);
    if (fd < 0) return fd;
    struct dyad_stat st;
    const uint64_t elf_max = MIN((uint64_t)CONFIG_FS_SIZE, 262144ULL);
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
    uint8_t *buf = kmalloc((size_t)st.st_size, MEM_KERNEL);
    if (!buf) { vfs_close(fd); return -ENOMEM; }
    size_t got_total = 0;
    while (got_total < (size_t)st.st_size) {
        ssize_t n = vfs_read(fd, buf + got_total, (size_t)st.st_size - got_total);
        if (n <= 0) { vfs_close(fd); kfree(buf); return -EIO; }
        got_total += (size_t)n;
    }
    vfs_close(fd);
    ssize_t n = (ssize_t)got_total;

    uint8_t identity[32] = {0};
#ifndef HOST_TEST
    if (sha256_digest(buf, (size_t)n, identity) < 0) { kfree(buf); return -EIO; }
    if (digest && memcmp(digest, identity, sizeof(identity))) { kfree(buf); return -ENOEXEC; }
#endif
    void *entry = NULL, *base = NULL;
    size_t sz = 0;
    int r = elf_load_profile(buf, (size_t)n, &entry, &base, &sz, protected);
    kfree(buf);
    if (r < 0) return r;

    const char *bname = strrchr(path, '/');
    bname = bname ? bname + 1 : path;
    struct proc *p = proc_alloc(bname, proc_current()->pid);
    if (!p) { elf_release(base); return -EAGAIN; }
    if (checkpoint_size) {
        p->checkpoint = kmalloc(checkpoint_size, MEM_INTERNAL);
        if (!p->checkpoint) {
            elf_release(base);
            proc_discard(p);
            return -ENOMEM;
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
    p->brk_base = entry;
#ifndef HOST_TEST
    p->protected = protected;
    p->arena = ((uintptr_t)base - APP_IRAM) / APP_IRAM_SIZE;
    if (protected || snapshot) {
        unsigned arena = ((uintptr_t)base - APP_IRAM) / APP_IRAM_SIZE;
        p->user_stack = proc_stack_for_arena(arena);
        memset(p->user_stack, 0, PROC_USER_STACK);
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
    elf_release(base);
    proc_discard(p);
    return r;
}

int exec_spawn(const char *path, char *const argv[], char *const envp[],
               const struct dyad_spawn_attr *attr)
{
    (void)envp;
    return spawn_image(path, argv, attr, NULL, NULL, 0, NULL);
}
