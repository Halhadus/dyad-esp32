/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>

long dyad_syscall(long nr, long a1, long a2, long a3, long a4, long a5, long a6)
{
    register long r2 __asm__("a2") = nr;
    register long r6 __asm__("a6") = a1;
    register long r3 __asm__("a3") = a2;
    register long r4 __asm__("a4") = a3;
    register long r5 __asm__("a5") = a4;
    register long r8 __asm__("a8") = a5;
    register long r9 __asm__("a9") = a6;
    __asm__ volatile("syscall"
                     : "+r"(r2)
                     : "r"(r6), "r"(r3), "r"(r4), "r"(r5), "r"(r8), "r"(r9)
                     : "memory");
    return r2;
}

void _exit(int code) { dyad_syscall(SYS_exit, code, 0, 0, 0, 0, 0); for (;;) { } }
int  dyad_open(const char *path, int flags, int mode) { return (int)dyad_syscall(SYS_open, (long)path, flags, mode, 0, 0, 0); }
int  dyad_close(int fd) { return (int)dyad_syscall(SYS_close, fd, 0, 0, 0, 0, 0); }
long dyad_read(int fd, void *buf, size_t n) { return dyad_syscall(SYS_read, fd, (long)buf, (long)n, 0, 0, 0); }
long dyad_write(int fd, const void *buf, size_t n) { return dyad_syscall(SYS_write, fd, (long)buf, (long)n, 0, 0, 0); }
int  dyad_ioctl(int fd, uint32_t cmd, void *arg) { return (int)dyad_syscall(SYS_ioctl, fd, cmd, (long)arg, 0, 0, 0); }
int  dyad_sysinfo(struct dyad_sysinfo *si) { return (int)dyad_syscall(SYS_sysinfo, (long)si, 0, 0, 0, 0, 0); }
int  dyad_meminfo(struct dyad_meminfo *mi) { return (int)dyad_syscall(SYS_meminfo, (long)mi, 0, 0, 0, 0, 0); }
int  dyad_getrandom(void *buf, size_t n) { return (int)dyad_syscall(SYS_getrandom, (long)buf, (long)n, 0, 0, 0, 0); }
int  dyad_thread_create(void (*entry)(void *), void *arg, const struct dyad_thread_attr *attr) { return (int)dyad_syscall(SYS_thread_create, (long)entry, (long)arg, (long)attr, 0, 0, 0); }
int  dyad_thread_join(int tid, void **retval) { return (int)dyad_syscall(SYS_thread_join, tid, (long)retval, 0, 0, 0, 0); }
void dyad_yield(void) { dyad_syscall(SYS_yield, 0, 0, 0, 0, 0, 0); }
int  dyad_klog(int level, const char *msg) { if (!msg) return -DYAD_EINVAL; size_t n = 0; while (n < 512 && msg[n]) n++; return (int)dyad_syscall(SYS_klog, level, (long)msg, (long)n, 0, 0, 0); }
void *dyad_mmap(size_t len, int flags) { return (void *)dyad_syscall(SYS_mmap, 0, (long)len, DYAD_PROT_READ | DYAD_PROT_WRITE, flags, -1, 0); }
int  dyad_munmap(void *addr, size_t len) { return (int)dyad_syscall(SYS_munmap, (long)addr, (long)len, 0, 0, 0, 0); }
int  dyad_kobj_create(int type, int flags, uint32_t init) { return (int)dyad_syscall(SYS_kobj_create, type, flags, init, 0, 0, 0); }
int  dyad_kobj_wait(int handle, int64_t timeout_us) { return (int)dyad_syscall(SYS_kobj_wait, handle, (long)(uint32_t)timeout_us, (long)(uint32_t)((uint64_t)timeout_us >> 32), 0, 0, 0); }
int  dyad_kobj_signal(int handle, uint32_t arg) { return (int)dyad_syscall(SYS_kobj_signal, handle, arg, 0, 0, 0, 0); }
int  dyad_kobj_destroy(int handle) { return (int)dyad_syscall(SYS_kobj_destroy, handle, 0, 0, 0, 0, 0); }

int dyad_region_create(size_t size, uint32_t flags) { return (int)dyad_syscall(SYS_region_create, (long)size, flags, 0, 0, 0, 0); }
long dyad_region_read(int handle, size_t offset, void *dst, size_t size) { return dyad_syscall(SYS_region_read, handle, (long)offset, (long)dst, (long)size, 0, 0); }
long dyad_region_write(int handle, size_t offset, const void *src, size_t size) { return dyad_syscall(SYS_region_write, handle, (long)offset, (long)src, (long)size, 0, 0); }
int dyad_region_destroy(int handle) { return (int)dyad_syscall(SYS_region_destroy, handle, 0, 0, 0, 0, 0); }
int dyad_region_info(int handle, struct dyad_region_info *out) { return (int)dyad_syscall(SYS_region_info, handle, (long)out, 0, 0, 0, 0); }

void *memset(void *dst, int value, size_t size)
{
    unsigned char *p = dst;
    while (size--) *p++ = (unsigned char)value;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t size)
{
    unsigned char *out = dst;
    const unsigned char *in = src;
    while (size--) *out++ = *in++;
    return dst;
}

int dyad_checkpoint_move(const void *buf, size_t size)
{
    return (int)dyad_syscall(SYS_checkpoint_save, (long)buf, (long)size, 0, 0, 0, 0);
}

int dyad_checkpoint_read(void *buf, size_t capacity)
{
    return (int)dyad_syscall(SYS_checkpoint_rest, (long)buf, (long)capacity, 0, 0, 0, 0);
}
