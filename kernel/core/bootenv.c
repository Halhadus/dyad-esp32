/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/vfs.h>
#include <dyad/proc.h>
#include <dyad/sched.h>

struct boot_info g_boot_info;

#define BOOTINFO_ADDR   0x50001fe0u
#define AUTOSTART_MAX_BUF 1024u
#define AUTOSTART_MAX_LEN 95u
#define AUTOSTART_MAX_ENTRIES 16u

void boot_info_init(void)
{
    const volatile struct boot_info *handoff = (const volatile struct boot_info *)(uintptr_t)BOOTINFO_ADDR;
    if (handoff->magic == BOOTINFO_MAGIC) {
        g_boot_info.magic = handoff->magic;
        g_boot_info.kernel_addr = handoff->kernel_addr;
        g_boot_info.reset_reason = handoff->reset_reason;
        g_boot_info.stage0_version = handoff->stage0_version;
        g_boot_info.flags = handoff->flags;
    } else {
        memset(&g_boot_info, 0, sizeof(g_boot_info));
        g_boot_info.magic = BOOTINFO_MAGIC;
        g_boot_info.kernel_addr = CONFIG_KERNEL_ADDR;
    }
}

/* Parse a single line from /etc/autostart into a NUL-terminated executable path.
 * Returns 1 when a path is extracted, 0 for blank/comment lines, or -ENAMETOOLONG. */
int autostart_parse_line(const char *line, size_t len, char *out, size_t out_cap)
{
    if (!line || !out || out_cap < 2u) return -EINVAL;
    size_t i = 0;
    while (i < len && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) i++;
    if (i >= len || line[i] == '#' || line[i] == '\n') return 0;
    size_t start = i;
    while (i < len && line[i] != '\n' && line[i] != '\r' && line[i] != '#') i++;
    while (i > start && (line[i - 1u] == ' ' || line[i - 1u] == '\t')) i--;
    size_t plen = i - start;
    if (plen == 0u) return 0;
    if (plen >= out_cap) return -ENAMETOOLONG;
    memcpy(out, line + start, plen);
    out[plen] = '\0';
    return 1;
}

#ifndef HOST_TEST
XIP_TEXT int autostart_run(const char *path)
{
    if (!path || !path[0]) path = "/etc/autostart";
    int fd = vfs_open(path, DYAD_O_RDONLY, 0);
    if (fd < 0) return fd;

    char buf[AUTOSTART_MAX_BUF + 1u];
    size_t total = 0;
    while (total < AUTOSTART_MAX_BUF) {
        ssize_t n = vfs_read(fd, buf + total, AUTOSTART_MAX_BUF - total);
        if (n < 0) { (void)vfs_close(fd); return (int)n; }
        if (n == 0) break;
        total += (size_t)n;
    }
    if (total == AUTOSTART_MAX_BUF) {
        char extra;
        ssize_t n = vfs_read(fd, &extra, 1);
        if (n < 0) { (void)vfs_close(fd); return (int)n; }
        if (n > 0 && extra != '\n')
            while (total > 0 && buf[total - 1] != '\n') total--;
    }
    (void)vfs_close(fd);
    buf[total] = '\0';

    unsigned launched = 0;
    size_t pos = 0;
    while (pos < total && launched < AUTOSTART_MAX_ENTRIES) {
        size_t end = pos;
        while (end < total && buf[end] != '\n') end++;
        char cmdline[AUTOSTART_MAX_LEN + 1u];
        int pr = autostart_parse_line(buf + pos, end - pos, cmdline, sizeof(cmdline));
        pos = (end < total) ? (end + 1u) : total;
        if (pr == 0) continue;
        if (pr < 0) {
            klog_warn("autostart", "skipped oversized line in %s", path);
            continue;
        }
        /* Split optional background marker ('&') at end of line */
        bool bg = false;
        size_t clen = strlen(cmdline);
        if (clen > 0u && cmdline[clen - 1u] == '&') {
            bg = true;
            cmdline[--clen] = '\0';
            while (clen > 0u && (cmdline[clen - 1u] == ' ' || cmdline[clen - 1u] == '\t'))
                cmdline[--clen] = '\0';
        }
        if (cmdline[0] != '/') {
            klog_warn("autostart", "ignoring relative path '%s'", cmdline);
            continue;
        }
        /* Split executable path from optional space-separated argument */
        char *sp = cmdline;
        while (*sp && *sp != ' ' && *sp != '\t') sp++;
        char *argv_buf[3] = { cmdline, NULL, NULL };
        if (*sp) {
            *sp++ = '\0';
            while (*sp == ' ' || *sp == '\t') sp++;
            if (*sp) argv_buf[1] = sp;
        }
        struct dyad_spawn_attr attr;
        memset(&attr, 0, sizeof(attr));
        int pid = exec_spawn(cmdline, argv_buf[1] ? argv_buf : NULL, NULL, &attr);
        if (pid < 0) {
            klog_warn("autostart", "failed to start %s (%d)", cmdline, pid);
            continue;
        }
        launched++;
        klog_info("autostart", "started %s (pid=%d%s)", cmdline, pid, bg ? ", bg" : "");
        if (!bg) {
            int st = 0;
            for (int w = 0; w < 2500; w++) {
                int wr = proc_waitpid(pid, &st, DYAD_WAIT_NOHANG);
                if (wr > 0 || wr < 0) break;
                sched_sleep_us(2000);
            }
        }
    }
    return (int)launched;
}
#endif
