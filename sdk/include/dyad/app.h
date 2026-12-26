/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_APP_H
#define DYAD_APP_H

#include <stdint.h>
#include <stddef.h>
#include <uapi/dyad/syscall_nr.h>
#include <uapi/dyad/types.h>
#include <uapi/dyad/ioctl.h>

long dyad_syscall(long nr, long a1, long a2, long a3, long a4, long a5, long a6);
int dyad_checkpoint_move(const void *buf, size_t size);
int dyad_checkpoint_read(void *buf, size_t capacity);

void _exit(int code) __attribute__((noreturn));
int  dyad_open(const char *path, int flags, int mode);
int  dyad_close(int fd);
long dyad_read(int fd, void *buf, size_t n);
long dyad_write(int fd, const void *buf, size_t n);
int  dyad_ioctl(int fd, uint32_t cmd, void *arg);
int  dyad_sysinfo(struct dyad_sysinfo *si);
int  dyad_meminfo(struct dyad_meminfo *mi);
int  dyad_getrandom(void *buf, size_t n);
int  dyad_thread_create(void (*entry)(void *), void *arg, const struct dyad_thread_attr *attr);
int  dyad_thread_join(int tid, void **retval);
void dyad_yield(void);
int  dyad_klog(int level, const char *msg);
void *dyad_mmap(size_t len, int flags);
int  dyad_munmap(void *addr, size_t len);
int  dyad_kobj_create(int type, int flags, uint32_t init);
int  dyad_kobj_wait(int handle, int64_t timeout_us);
int  dyad_kobj_signal(int handle, uint32_t arg);
int  dyad_kobj_destroy(int handle);

int dyad_region_create(size_t size, uint32_t flags);
long dyad_region_read(int handle, size_t offset, void *dst, size_t size);
long dyad_region_write(int handle, size_t offset, const void *src, size_t size);
int dyad_region_destroy(int handle);
int dyad_region_info(int handle, struct dyad_region_info *out);

#endif
