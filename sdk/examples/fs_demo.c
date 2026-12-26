/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Example: LittleFS file create, write, stat, read-back verification, and unlink. */
#include <dyad/app.h>

int main(void)
{
    static const char path[] = "/tmp/fs_demo.txt";
    static const char payload[] = "dyad littlefs check";
    const size_t plen = sizeof(payload) - 1;
    char buf[64];

    int fd = dyad_open(path, DYAD_O_WRONLY | DYAD_O_CREAT | DYAD_O_TRUNC, 0644);
    if (fd < 0) return 1;
    if (dyad_write(fd, payload, plen) != (long)plen) {
        dyad_close(fd);
        dyad_syscall(SYS_unlink, (long)path, 0, 0, 0, 0, 0);
        return 2;
    }
    if (dyad_close(fd) < 0) {
        dyad_syscall(SYS_unlink, (long)path, 0, 0, 0, 0, 0);
        return 3;
    }

    struct dyad_stat st;
    if (dyad_syscall(SYS_stat, (long)path, (long)&st, 0, 0, 0, 0) < 0 || st.st_size != plen) {
        dyad_syscall(SYS_unlink, (long)path, 0, 0, 0, 0, 0);
        return 4;
    }

    fd = dyad_open(path, DYAD_O_RDONLY, 0);
    if (fd < 0) {
        dyad_syscall(SYS_unlink, (long)path, 0, 0, 0, 0, 0);
        return 5;
    }
    long n = dyad_read(fd, buf, sizeof(buf));
    dyad_close(fd);
    dyad_syscall(SYS_unlink, (long)path, 0, 0, 0, 0, 0);

    if (n != (long)plen) return 6;
    for (size_t i = 0; i < plen; i++) {
        if (buf[i] != payload[i]) return 7;
    }

    dyad_klog(DYAD_LOG_INFO, "fs_demo: PASS");
    return 0;
}
