/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/shell.h>
#include <dyad/vfs.h>
#include <dyad/dev.h>
#include <dyad/mm.h>
#include <dyad/proc.h>
#include <dyad/xipfs.h>
#include <dyad/sched.h>
#include <dyad/power.h>
#include <dyad/log.h>
#include <dyad/trace.h>
#include <dyad/irq.h>
#include <dyad/gdma.h>
#include <dyad/accel.h>
#include <dyad/rgroup.h>
#include <dyad/devmodel.h>
#include <dyad/ipc.h>
#include <dyad/block.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <uapi/dyad/ioctl.h>
#include <uapi/dyad/pm.h>

extern int uart0_write_bytes(const char *s, size_t n, bool raw);
extern int usb_cdc_write_bytes(const char *s, size_t n, bool raw);
extern void host_reboot(void);
extern unsigned smp_online_count(void);
extern void wdt_enable_rwdt(uint32_t timeout_ms);
extern void wdt_disable_rwdt(void);

#define SH_LINE_MAX 128
#define SH_ARGS_MAX 12

static char sh_line[2][SH_LINE_MAX];
static size_t sh_len[2], sh_echo_pos[2];
static bool sh_overflow[2];
static bool sh_last_cr[2];
static bool sh_uart;
static char sh_io_buf[512];
static char sh_fmt_buf[320];

static void sh_write(const char *s, size_t n)
{
    if (!n) return;
    if (sh_uart) { uart0_write_bytes(s, n, false); return; }
    usb_cdc_write_bytes(s, n, false);
}

static void sh_puts(const char *s) { sh_write(s, strlen(s)); }

static void sh_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(sh_fmt_buf, sizeof(sh_fmt_buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(sh_fmt_buf)) n = (int)sizeof(sh_fmt_buf) - 1;
    sh_write(sh_fmt_buf, (size_t)n);
}

static void sh_prompt(void)
{
    char cwd[96];
    if (vfs_getcwd(cwd, sizeof(cwd)) < 0) strlcpy(cwd, "/", sizeof(cwd));
    sh_printf("dyad:%s> ", cwd);
}

static void sh_err(const char *cmd, int rc) { sh_printf("%s: %d\n", cmd, rc); }

static int sh_parse_u32(const char *s, uint32_t *out)
{
    if (!s || !*s) return -EINVAL;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 0);
    if (end == s || *end) return -EINVAL;
    *out = (uint32_t)v;
    return 0;
}

static int sh_parse_i32(const char *s, int32_t *out)
{
    if (!s || !*s) return -EINVAL;
    char *end = NULL;
    long v = strtol(s, &end, 0);
    if (end == s || *end) return -EINVAL;
    *out = (int32_t)v;
    return 0;
}

static int sh_match(const char *w, const char *const *tbl, int n)
{
    for (int i = 0; i < n; i++)
        if (strcmp(w, tbl[i]) == 0) return i;
    return -1;
}

static int sh_dev_ioctl(const char *path, int flags, uint32_t cmd, void *arg)
{
    int fd = vfs_open(path, flags, 0);
    if (fd < 0) return fd;
    int r = vfs_ioctl(fd, cmd, arg);
    vfs_close(fd);
    return r;
}

static void sh_dev_cat(const char *path)
{
    int fd = vfs_open(path, DYAD_O_RDONLY, 0);
    if (fd < 0) { sh_err(path, fd); return; }
    for (;;) {
        ssize_t n = vfs_read(fd, sh_io_buf, sizeof(sh_io_buf));
        if (n < 0) { sh_err(path, (int)n); break; }
        if (n == 0) break;
        sh_write(sh_io_buf, (size_t)n);
    }
    vfs_close(fd);
}

static void cmd_help(int argc, char *argv[])
{
    (void)argc; (void)argv;
    sh_puts("sys: help clear uname uptime mem free df ps log trace irq dma accel rgroup qos sched lock blk ipc zones mounts devices perf dev crash bootinfo autostart update bench selftest reboot\n"
            "fs:  pwd cd ls cat echo touch cp mv rm mkdir rmdir stat hexdump\n"
            "run: exec/run <path> [bg] | kill <pid>\n"
            "hw:  pm sleep pin gpio led btn temp rng radio usb efuse dsp dbg cache wdt timer adc i2c\n");
}

static void cmd_clear(int argc, char *argv[]) { (void)argc; (void)argv; sh_puts("\033[2J\033[H"); }

static void cmd_uname(int argc, char *argv[])
{
    (void)argc; (void)argv;
    sh_printf("%s %s (xtensa-esp32s3 cpus=%u parked=%u)\n",
              DYAD_NAME, DYAD_VERSION,
              smp_online_count(), (unsigned)smp_ap_parked());
}

static void cmd_uptime(int argc, char *argv[])
{
    (void)argc; (void)argv;
    uint64_t ms = ktime_get_ms();
    sh_printf("%u.%03u s\n", (unsigned)(ms / 1000u), (unsigned)(ms % 1000u));
}

static void cmd_mem(int argc, char *argv[])
{
    (void)argc; (void)argv;
    size_t px_bytes = 0, sp_free = 0, sp_total = 0;
    uint32_t px_count = 0;
    bool sp_reclaimed = false;
    psram_exec_stats(&px_bytes, &px_count);
    elf_sram_pool_stats(&sp_free, &sp_total, &sp_reclaimed);
    sh_printf("internal: %u/%u (max %u)\npsram:    %u/%u (max %u) %uMHz exec=%u (%uB, %u apps)\napp_iram: %s (%u/%u)\n",
              (unsigned)heap_free_bytes(MEM_INTERNAL), (unsigned)heap_total_bytes(MEM_INTERNAL),
              (unsigned)heap_largest_free(MEM_INTERNAL),
              (unsigned)heap_free_bytes(MEM_PSRAM), (unsigned)heap_total_bytes(MEM_PSRAM),
              (unsigned)heap_largest_free(MEM_PSRAM),
              (unsigned)psram_freq_mhz(), psram_exec_available() ? 1u : 0u,
              (unsigned)px_bytes, (unsigned)px_count,
              sp_reclaimed ? "reclaimed" : "pool",
              (unsigned)sp_free, (unsigned)sp_total);
    size_t xip_bytes;
    unsigned xip_count;
    xipfs_stats(&xip_bytes, &xip_count);
    sh_printf("flash_xip: %uB (%u apps), static RAM %u/%uB\n", (unsigned)xip_bytes,
              xip_count, (unsigned)elf_xip_ram_used(), (unsigned)xipfs_ram_reserved());
}

static void cmd_df(int argc, char *argv[])
{
    const char *p = argc > 1 ? argv[1] : "/";
    struct dyad_statfs st;
    int r = vfs_statfs(p, &st);
    if (r < 0) { sh_err("df", r); return; }
    sh_printf("%s: bsize=%u blocks=%u free=%u avail=%uB\n",
              p, (unsigned)st.f_bsize, (unsigned)st.f_blocks,
              (unsigned)st.f_bfree, (unsigned)(st.f_bfree * st.f_bsize));
}

static void cmd_ps(int argc, char *argv[])
{
    (void)argc; (void)argv;
    static int pids[CONFIG_MAX_PROCS], ppids[CONFIG_MAX_PROCS];
    static uint8_t states[CONFIG_MAX_PROCS];
    static char names[CONFIG_MAX_PROCS][32];
    int n = proc_list(pids, ppids, states, names, CONFIG_MAX_PROCS);
    sh_puts("PID  PPID STATE   NAME\n");
    for (int i = 0; i < n; i++)
        sh_printf("%-4d %-4d %-7s %s\n", pids[i], ppids[i],
                  states[i] == PROC_RUNNING ? "RUN" : states[i] == PROC_ZOMBIE ? "ZOMBIE" : "?",
                  names[i]);
}

extern void klog_set_console(bool uart0_en, bool usb_en);
extern void klog_get_console(bool *uart0_en, bool *usb_en);
extern void klog_clear(void);

static void cmd_log(int argc, char *argv[])
{
    if (argc >= 2 && (!strcmp(argv[1], "clear") || !strcmp(argv[1], "-c"))) {
        if (!strcmp(argv[1], "-c")) {
            size_t cur = 0;
            for (;;) {
                size_t n = klog_read(&cur, sh_io_buf, sizeof(sh_io_buf));
                if (!n) break;
                sh_write(sh_io_buf, n);
            }
        }
        klog_clear();
        if (!strcmp(argv[1], "clear")) sh_puts("cleared\n");
        return;
    }
    if (argc >= 2 && !strcmp(argv[1], "console")) {
        if (argc >= 3) {
            if (!strcmp(argv[2], "on")) klog_set_console(true, true);
            else if (!strcmp(argv[2], "off")) klog_set_console(false, false);
            else if (!strcmp(argv[2], "uart")) klog_set_console(true, false);
            else if (!strcmp(argv[2], "usb")) klog_set_console(false, true);
            else { sh_err("log", -EINVAL); return; }
        }
        bool u = false, s = false;
        klog_get_console(&u, &s);
        sh_printf("klog console: uart0=%u usb=%u\n", (unsigned)u, (unsigned)s);
        return;
    }
    if (argc >= 2 && !strcmp(argv[1], "level")) {
        if (argc >= 3) {
            if (!strcmp(argv[2], "emerg")) klog_set_level(LOG_EMERG);
            else if (!strcmp(argv[2], "err")) klog_set_level(LOG_ERR);
            else if (!strcmp(argv[2], "warn")) klog_set_level(LOG_WARN);
            else if (!strcmp(argv[2], "notice")) klog_set_level(LOG_NOTICE);
            else if (!strcmp(argv[2], "info")) klog_set_level(LOG_INFO);
            else if (!strcmp(argv[2], "debug")) klog_set_level(LOG_DEBUG);
            else if (!strcmp(argv[2], "trace")) klog_set_level(LOG_TRACE);
            else if (!strcmp(argv[2], "off")) klog_set_level(LOG_OFF);
            else if (argv[2][0] >= '0' && argv[2][0] <= '8' && !argv[2][1])
                klog_set_level(argv[2][0] - '0');
            else { sh_err("log", -EINVAL); return; }
        }
        sh_printf("klog level=%d\n", klog_get_level());
        return;
    }
    if (argc >= 2 && !strcmp(argv[1], "mode")) {
        static const char *const mnames[] = { "quiet", "normal", "verbose", "debug", "trace" };
        if (argc >= 3) {
            if (!strcmp(argv[2], "quiet")) klog_set_mode(LOG_MODE_QUIET);
            else if (!strcmp(argv[2], "normal")) klog_set_mode(LOG_MODE_NORMAL);
            else if (!strcmp(argv[2], "verbose")) klog_set_mode(LOG_MODE_VERBOSE);
            else if (!strcmp(argv[2], "debug")) klog_set_mode(LOG_MODE_DEBUG);
            else if (!strcmp(argv[2], "trace")) klog_set_mode(LOG_MODE_TRACE);
            else { sh_err("log", -EINVAL); return; }
        }
        int m = klog_get_mode();
        sh_printf("klog mode=%s level=%d\n", (m >= 0 && m < 5) ? mnames[m] : "?", klog_get_level());
        return;
    }
    if (argc >= 2 && !strcmp(argv[1], "subsys")) {
        uint32_t m = 0;
        if (argc >= 3 && !sh_parse_u32(argv[2], &m)) klog_set_subsys_mask(m);
        sh_printf("subsys_mask=0x%08x\n", (unsigned)klog_get_subsys_mask());
        return;
    }
    if (argc >= 2 && !strcmp(argv[1], "stats")) {
        char buf[512];
        int n = klog_format_stats(buf, sizeof(buf));
        if (n > 0) sh_write(buf, (size_t)n);
        return;
    }
    size_t cur = 0;
    for (;;) {
        size_t n = klog_read(&cur, sh_io_buf, sizeof(sh_io_buf));
        if (!n) break;
        sh_write(sh_io_buf, n);
    }
}

static void cmd_dev(int argc, char *argv[])
{
    (void)argc; (void)argv;
    const char *name = NULL;
    int cnt = 0;
    while (dev_enumerate(cnt, &name) == 0) { sh_printf("/dev/%s\n", name); cnt++; }
    sh_printf("(%d)\n", cnt);
}

static void cmd_pwd(int argc, char *argv[])
{
    (void)argc; (void)argv;
    char cwd[96];
    int r = vfs_getcwd(cwd, sizeof(cwd));
    if (r < 0) sh_err("pwd", r); else sh_printf("%s\n", cwd);
}

static void cmd_cd(int argc, char *argv[])
{
    int r = vfs_chdir(argc > 1 ? argv[1] : "/");
    if (r < 0) sh_err("cd", r);
}

static void cmd_ls(int argc, char *argv[])
{
    char cwd[96], abs[96], child[160];
    const char *path = argc > 1 ? argv[1] : (vfs_getcwd(cwd, sizeof(cwd)) < 0 ? "/" : cwd);
    int r = vfs_resolve_path(path, abs, sizeof(abs));
    if (r < 0) { sh_err("ls", r); return; }
    int fd = vfs_open(abs, DYAD_O_RDONLY | DYAD_O_DIRECTORY, 0);
    if (fd < 0) {
        struct dyad_stat st;
        if (vfs_stat(abs, &st) == 0) sh_printf("%s (%llu)\n", abs, (unsigned long long)st.st_size);
        else sh_err("ls", fd);
        return;
    }
    struct dyad_dirent ents[4];
    for (;;) {
        int n = vfs_getdents(fd, ents, sizeof(ents));
        if (n <= 0) { if (n < 0) sh_err("ls", n); break; }
        for (int i = 0; i < n / (int)sizeof(ents[0]); i++) {
            const char *nm = ents[i].d_name;
            if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
            if (ents[i].d_type == DYAD_DT_DIR) sh_printf("d        -  %s/\n", nm);
            else if (ents[i].d_type == DYAD_DT_CHR) sh_printf("c        -  %s\n", nm);
            else {
                struct dyad_stat st;
                snprintf(child, sizeof(child), "%s/%s", abs[1] ? abs : "", nm);
                unsigned long long sz = vfs_stat(child, &st) == 0 ? st.st_size : 0;
                sh_printf("- %8llu  %s\n", sz, nm);
            }
        }
    }
    vfs_close(fd);
}

static int sh_copy_fd(int in_fd, int out_fd)
{
    for (;;) {
        ssize_t n = vfs_read(in_fd, sh_io_buf, sizeof(sh_io_buf));
        if (n <= 0) return (int)n;
        if (out_fd < 0) { sh_write(sh_io_buf, (size_t)n); continue; }
        for (ssize_t off = 0; off < n; ) {
            ssize_t w = vfs_write(out_fd, sh_io_buf + off, (size_t)(n - off));
            if (w <= 0) return w < 0 ? (int)w : -EIO;
            off += w;
        }
    }
}

static bool sh_same_path(const char *a, const char *b)
{
    char pa[96], pb[96];
    return vfs_resolve_path(a, pa, sizeof(pa)) == 0 &&
           vfs_resolve_path(b, pb, sizeof(pb)) == 0 &&
           strcmp(pa, pb) == 0;
}

static void cmd_cat(int argc, char *argv[])
{
    if (argc < 2) { sh_err("cat", -EINVAL); return; }
    bool redir = argc >= 3 && (!strcmp(argv[2], ">") || !strcmp(argv[2], ">>"));
    if (redir && argc < 4) { sh_err("cat", -EINVAL); return; }
    if (redir && sh_same_path(argv[1], argv[3])) { sh_err("cat", -EINVAL); return; }
    int in_fd = vfs_open(argv[1], DYAD_O_RDONLY, 0);
    if (in_fd < 0) { sh_err("cat", in_fd); return; }
    int out_fd = -1;
    if (redir) {
        out_fd = vfs_open(argv[3], DYAD_O_WRONLY | DYAD_O_CREAT | (argv[2][1] ? DYAD_O_APPEND : DYAD_O_TRUNC), 0644);
        if (out_fd < 0) { vfs_close(in_fd); sh_err("cat", out_fd); return; }
    }
    int r = sh_copy_fd(in_fd, out_fd);
    int cr = out_fd >= 0 ? vfs_close(out_fd) : 0;
    vfs_close(in_fd);
    if (r < 0) sh_err("cat", r);
    else if (cr < 0) sh_err("cat", cr);
}

static void cmd_echo(int argc, char *argv[])
{
    int end = argc;
    const char *dst = NULL;
    bool app = false;
    if (argc >= 3 && (!strcmp(argv[argc - 2], ">") || !strcmp(argv[argc - 2], ">>"))) {
        app = argv[argc - 2][1] == '>';
        dst = argv[argc - 1];
        end = argc - 2;
    }
    size_t pos = 0;
    for (int i = 1; i < end && pos < sizeof(sh_io_buf) - 2; i++) {
        if (i > 1) sh_io_buf[pos++] = ' ';
        size_t l = MIN(strlen(argv[i]), sizeof(sh_io_buf) - 2 - pos);
        memcpy(sh_io_buf + pos, argv[i], l);
        pos += l;
    }
    sh_io_buf[pos++] = '\n';
    if (!dst) { sh_write(sh_io_buf, pos); return; }
    int fd = vfs_open(dst, DYAD_O_WRONLY | DYAD_O_CREAT | (app ? DYAD_O_APPEND : DYAD_O_TRUNC), 0644);
    if (fd < 0) { sh_err("echo", fd); return; }
    ssize_t w = 0;
    for (size_t off = 0; off < pos; ) {
        w = vfs_write(fd, sh_io_buf + off, pos - off);
        if (w <= 0) { if (w == 0) w = -EIO; break; }
        off += (size_t)w;
    }
    int cr = vfs_close(fd);
    if (w < 0) sh_err("echo", (int)w);
    else if (cr < 0) sh_err("echo", cr);
}

static void cmd_cp(int argc, char *argv[])
{
    if (argc < 3 || sh_same_path(argv[1], argv[2])) { sh_err("cp", -EINVAL); return; }
    int in_fd = vfs_open(argv[1], DYAD_O_RDONLY, 0);
    if (in_fd < 0) { sh_err("cp", in_fd); return; }
    int out_fd = vfs_open(argv[2], DYAD_O_WRONLY | DYAD_O_CREAT | DYAD_O_TRUNC, 0644);
    if (out_fd < 0) { vfs_close(in_fd); sh_err("cp", out_fd); return; }
    int r = sh_copy_fd(in_fd, out_fd);
    int cr = vfs_close(out_fd);
    vfs_close(in_fd);
    if (r < 0) sh_err("cp", r);
    else if (cr < 0) sh_err("cp", cr);
}

static void cmd_touch(int argc, char *argv[])
{
    int fd = argc < 2 ? -EINVAL : vfs_open(argv[1], DYAD_O_WRONLY | DYAD_O_CREAT, 0644);
    if (fd < 0) sh_err("touch", fd); else vfs_close(fd);
}

static void cmd_fsop(int argc, char *argv[])
{
    const char *c = argv[0];
    int r = -EINVAL;
    if (!strcmp(c, "mv") && argc >= 3) r = vfs_rename(argv[1], argv[2]);
    else if (!strcmp(c, "rm") && argc >= 2) r = vfs_unlink(argv[1]);
    else if (!strcmp(c, "mkdir") && argc >= 2) r = vfs_mkdir(argv[1], 0755);
    else if (!strcmp(c, "rmdir") && argc >= 2) r = vfs_rmdir(argv[1]);
    if (r < 0) sh_err(c, r);
}

static void cmd_stat(int argc, char *argv[])
{
    struct dyad_stat st;
    int r = argc < 2 ? -EINVAL : vfs_stat(argv[1], &st);
    if (r < 0) { sh_err("stat", r); return; }
    uint32_t ft = st.st_mode & DYAD_S_IFMT;
    const char *k = (ft == DYAD_S_IFDIR) ? "dir" : (ft == DYAD_S_IFCHR) ? "chr" : "file";
    sh_printf("%s: type=%s mode=0%o size=%llu dev=0x%x\n",
              argv[1], k, (unsigned)st.st_mode, (unsigned long long)st.st_size, (unsigned)st.st_dev);
}

static void cmd_hexdump(int argc, char *argv[])
{
    uint32_t lim = 128;
    if (argc < 2 || (argc > 2 && sh_parse_u32(argv[2], &lim) < 0)) { sh_err("hexdump", -EINVAL); return; }
    if (lim > 1024) lim = 1024;
    int fd = vfs_open(argv[1], DYAD_O_RDONLY, 0);
    if (fd < 0) { sh_err("hexdump", fd); return; }
    for (uint32_t off = 0; off < lim; ) {
        ssize_t n = vfs_read(fd, sh_io_buf, MIN((size_t)(lim - off), (size_t)16));
        if (n <= 0) break;
        sh_printf("%04x: ", (unsigned)off);
        for (ssize_t i = 0; i < 16; i++)
            if (i < n) sh_printf("%02x ", (unsigned)(uint8_t)sh_io_buf[i]);
            else sh_puts("   ");
        for (ssize_t i = 0; i < n; i++) {
            uint8_t c = (uint8_t)sh_io_buf[i];
            char ch = (c >= 0x20 && c <= 0x7e) ? (char)c : '.';
            sh_write(&ch, 1);
        }
        sh_puts("\n");
        off += (uint32_t)n;
    }
    vfs_close(fd);
}

static XIP_TEXT void cmd_exec(int argc, char *argv[])
{
    if (argc < 2) { sh_err("exec", -EINVAL); return; }
    struct dyad_spawn_attr attr;
    memset(&attr, 0, sizeof(attr));
    bool bg = false;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "bg")) bg = true;
    }
    int pid = exec_spawn(argv[1], NULL, NULL, &attr);
    if (pid < 0) { sh_err("exec", pid); return; }
    if (bg) { sh_printf("pid=%d\n", pid); return; }
    int st = 0;
    ktime_t deadline = ktime_get_us() + 5000000;
    do {
        int wr = proc_waitpid(pid, &st, DYAD_WAIT_NOHANG);
        if (wr > 0) { sh_printf("pid=%d exited status=%d\n", pid, st); return; }
        if (wr < 0) { sh_err("wait", wr); return; }
        sched_sleep_us(2000);
    } while (ktime_get_us() < deadline);
    sh_printf("pid=%d running\n", pid);
}

static void cmd_kill(int argc, char *argv[])
{
    int32_t pid = 0;
    int r = (argc < 2 || sh_parse_i32(argv[1], &pid) < 0) ? -EINVAL : proc_kill(pid, 9);
    if (r < 0) sh_err("kill", r);
}

static void cmd_pm(int argc, char *argv[])
{
    static const char *const govs[] = { "perf", "ondemand", "powersave", "conservative", "loadutil", "userspace" };
    struct dyad_pm_state st;
    power_snapshot(&st);
    if (argc < 2 || !strcmp(argv[1], "status")) {
        sh_printf("cpu=%uMHz min=%u max=%u gov=%s cstate=%u delay=%ums\n",
                  (unsigned)st.cpu_mhz, (unsigned)st.min_mhz, (unsigned)st.max_mhz,
                  st.governor < 6 ? govs[st.governor] : "?",
                  (unsigned)st.cstate, (unsigned)st.idle_delay_ms);
        for (unsigned i = 0; i < DYAD_PM_UNIT_COUNT; i++) {
            const struct dyad_pm_unit_state *u = &st.units[i];
            sh_printf(" %2u %-10s en=%u r=%u %s +%u/-%u\n", i, u->name,
                      (unsigned)u->enabled, (unsigned)u->refs, u->policy ? "on" : "auto",
                      (unsigned)u->resumes, (unsigned)u->suspends);
        }
        return;
    }
    int r = -EINVAL;
    uint32_t v = 0;
    if (!strcmp(argv[1], "gov") && argc >= 3) {
        int g = sh_match(argv[2], govs, 6);
        r = g < 0 ? -EINVAL : power_set_governor(g);
    } else if (!strcmp(argv[1], "min") && argc >= 3 && !sh_parse_u32(argv[2], &v)) r = power_ctl(DYAD_PWR_SET_MIN_MHZ, v);
    else if (!strcmp(argv[1], "max") && argc >= 3 && !sh_parse_u32(argv[2], &v)) r = power_ctl(DYAD_PWR_SET_MAX_MHZ, v);
    else if (!strcmp(argv[1], "cstate") && argc >= 3 && !sh_parse_u32(argv[2], &v)) r = power_ctl(DYAD_PWR_ALLOW_CSTATE, v);
    else if (!strcmp(argv[1], "delay") && argc >= 3 && !sh_parse_u32(argv[2], &v)) r = pm_runtime_delay(v);
    else if (!strcmp(argv[1], "unit") && argc >= 4) {
        int id = -1;
        if (!sh_parse_u32(argv[2], &v) && v < DYAD_PM_UNIT_COUNT) id = (int)v;
        else for (unsigned i = 0; i < DYAD_PM_UNIT_COUNT; i++)
            if (!strcmp(st.units[i].name, argv[2])) { id = (int)i; break; }
        unsigned pol = !strcmp(argv[3], "on") ? DYAD_PM_ON : !strcmp(argv[3], "auto") ? DYAD_PM_AUTO : 99u;
        if (id >= 0 && pol != 99u) r = pm_runtime_policy((unsigned)id, pol);
    }
    if (r < 0) sh_err("pm", r); else sh_puts("ok\n");
}

static void cmd_gpio(int argc, char *argv[])
{
    if (argc < 2 || !strcmp(argv[1], "info")) { sh_dev_cat("/dev/gpio_info"); return; }
    uint32_t pin = 0, val = 0;
    int r = -EINVAL;
    if (!strcmp(argv[1], "get") && argc >= 3 && !sh_parse_u32(argv[2], &pin) && pin <= 48u) {
        struct dyad_gpio_val gv = { .pin = (uint8_t)pin };
        r = sh_dev_ioctl("/dev/gpio_info", DYAD_O_RDWR, DYAD_GPIO_READ, &gv);
        if (!r) { sh_printf("gpio%u=%u\n", (unsigned)pin, (unsigned)gv.level); return; }
    } else if (!strcmp(argv[1], "set") && argc >= 4 && !sh_parse_u32(argv[2], &pin) && pin <= 48u && !sh_parse_u32(argv[3], &val)) {
        struct dyad_gpio_val gv = { .pin = (uint8_t)pin, .level = val ? 1 : 0 };
        r = sh_dev_ioctl("/dev/gpio_info", DYAD_O_RDWR, DYAD_GPIO_WRITE, &gv);
    } else if (!strcmp(argv[1], "cfg") && argc >= 4 && !sh_parse_u32(argv[2], &pin) && pin <= 48u) {
        struct dyad_gpio_cfg c = { .pin = (uint8_t)pin, .dir = !strcmp(argv[3], "out") };
        for (int i = 4; i < argc; i++) {
            if (!strcmp(argv[i], "pu")) c.pull = 1;
            else if (!strcmp(argv[i], "pd")) c.pull = 2;
            else if (!strcmp(argv[i], "od")) c.flags |= 1u;
        }
        r = sh_dev_ioctl("/dev/gpio_info", DYAD_O_RDWR, DYAD_GPIO_SET_CFG, &c);
    }
    if (r < 0) sh_err("gpio", r); else sh_puts("ok\n");
}

static void cmd_led(int argc, char *argv[])
{
    uint32_t rgb[3];
    if (argc < 4 || sh_parse_u32(argv[1], &rgb[0]) || sh_parse_u32(argv[2], &rgb[1]) ||
        sh_parse_u32(argv[3], &rgb[2]) || rgb[0] > 255u || rgb[1] > 255u || rgb[2] > 255u) {
        sh_err("led", -EINVAL);
        return;
    }
    uint32_t flags = 0;
    if (argc >= 5) {
        if (!strcmp(argv[4], "rgb")) flags = 1u;
        else if (!strcmp(argv[4], "grb")) flags = 0u;
        else { sh_err("led", -EINVAL); return; }
    }
    struct dyad_led l = { (uint8_t)rgb[0], (uint8_t)rgb[1], (uint8_t)rgb[2], 0, 0, (uint8_t)flags };
    int r = sh_dev_ioctl("/dev/led", DYAD_O_WRONLY, DYAD_LED_SET, &l);
    if (r < 0) sh_err("led", r); else sh_puts("ok\n");
}

static void cmd_btn(int argc, char *argv[])
{
    (void)argc; (void)argv;
    struct dyad_btn_state bs;
    int r = sh_dev_ioctl("/dev/button", DYAD_O_RDONLY, DYAD_BTN_GET_STATE, &bs);
    if (r < 0) sh_err("btn", r);
    else sh_printf("pressed=%u count=%u long=%u ms=%u\n", (unsigned)bs.pressed,
                   (unsigned)bs.press_count, (unsigned)bs.long_press_count, (unsigned)bs.last_duration_ms);
}

static void cmd_temp(int argc, char *argv[])
{
    (void)argc; (void)argv;
    struct dyad_thermal t;
    int r = thermal_get(&t);
    if (r < 0) { sh_err("temp", r); return; }
    int c10 = t.temp_c10;
    int mag = c10 < 0 ? -c10 : c10;
    sh_printf("temp=%s%d.%dC throttle=%u\n", c10 < 0 ? "-" : "", mag / 10, mag % 10,
              (unsigned)t.throttle);
}

static void cmd_rng(int argc, char *argv[])
{
    uint32_t want = 16;
    if (argc > 1 && sh_parse_u32(argv[1], &want)) { sh_err("rng", -EINVAL); return; }
    if (want > 64) want = 64;
    int fd = vfs_open("/dev/urandom", DYAD_O_RDONLY, 0);
    if (fd < 0) { sh_err("rng", fd); return; }
    uint8_t buf[64];
    ssize_t n = vfs_read(fd, buf, want);
    if (n >= 0) {
        for (ssize_t i = 0; i < n; i++) sh_printf("%02x", (unsigned)buf[i]);
        sh_puts("\n");
    } else sh_err("rng", (int)n);
    struct dyad_rng_stats st;
    if (!vfs_ioctl(fd, DYAD_RNG_STATS, &st))
        sh_printf("bytes=%u health_fail=%u source=%u\n", (unsigned)st.bytes, (unsigned)st.health_fail, (unsigned)st.source);
    vfs_close(fd);
}

static void cmd_radio(int argc, char *argv[])
{
    static const char *const modes[] = { "off", "wifi", "ble", "coex", "loopback" };
    int fd = vfs_open("/dev/radio", DYAD_O_RDWR, 0);
    if (fd < 0) { sh_err("radio", fd); return; }
    const char *sub = argc > 1 ? argv[1] : "state";
    int r = -EINVAL;
    if (!strcmp(sub, "caps")) {
        struct dyad_radio_caps c;
        r = vfs_ioctl(fd, DYAD_RADIO_GET_CAPS, &c);
        if (!r) sh_printf("wifi=%u ble=%u coex=%u tx_rx_ready=%u bw=%uMHz\n",
                          c.wifi_phy, c.ble_phy, c.coex, c.tx_rx_ready, (unsigned)c.max_mhz_bw);
    } else if (!strcmp(sub, "state")) {
        struct dyad_radio_state s;
        r = vfs_ioctl(fd, DYAD_RADIO_GET_STATE, &s);
        if (!r) sh_printf("pwr=%u mode=%u ch=%u dbm=%d cal=%u tx=%u rx=%u\n",
                          s.powered, s.mode, s.channel, s.tx_power_dbm, s.calibrated,
                          (unsigned)s.tx_frames, (unsigned)s.rx_frames);
    } else if (!strcmp(sub, "on")) {
        r = vfs_ioctl(fd, DYAD_RADIO_POWER_ON, NULL);
        if (!r) sh_puts("radio powered on\n");
    } else if (!strcmp(sub, "off")) {
        r = vfs_ioctl(fd, DYAD_RADIO_POWER_OFF, NULL);
        if (!r) sh_puts("radio powered off\n");
    } else if (!strcmp(sub, "cal")) {
        uint32_t len = 128;
        if (argc > 2 && sh_parse_u32(argv[2], &len)) { r = -EINVAL; }
        else {
            struct dyad_radio_cal cal = { len };
            r = vfs_ioctl(fd, DYAD_RADIO_CAL, &cal);
            if (!r) sh_printf("cal=%u\n", (unsigned)len);
        }
    } else if (!strcmp(sub, "mode") && argc >= 3) {
        int m = sh_match(argv[2], modes, 5);
        uint32_t ch = 1;
        int32_t dbm = 10;
        if (m < 0 || (argc > 3 && sh_parse_u32(argv[3], &ch)) || ch > 255u ||
            (argc > 4 && sh_parse_i32(argv[4], &dbm)) || dbm < -128 || dbm > 127) {
            r = -EINVAL;
        } else {
            struct dyad_radio_cfg cfg = { (uint8_t)m, (uint8_t)ch, (int8_t)dbm, 0 };
            r = vfs_ioctl(fd, DYAD_RADIO_SET_CFG, &cfg);
            if (!r) sh_printf("radio mode=%s\n", argv[2]);
        }
    } else if (!strcmp(sub, "tx") && argc >= 3) {
        ssize_t w = vfs_write(fd, argv[2], strlen(argv[2]));
        r = (int)w;
        if (w >= 0) sh_printf("tx=%dB\n", (int)w);
    } else if (!strcmp(sub, "rx")) {
        ssize_t n = vfs_read(fd, sh_io_buf, sizeof(sh_io_buf) - 1);
        r = (int)n;
        if (n >= 0) {
            for (ssize_t i = 0; i < n; i++) {
                uint8_t c = (uint8_t)sh_io_buf[i];
                if (c < 0x20 || c > 0x7e) sh_io_buf[i] = '.';
            }
            sh_io_buf[n] = '\0';
            sh_printf("rx=%dB: %s\n", (int)n, sh_io_buf);
        }
    }
    if (r < 0) sh_err("radio", r);
    vfs_close(fd);
}

static void cmd_usb(int argc, char *argv[])
{
    static const char *const modes[] = { "cdc", "hid", "msc", "vendor" };
    if (argc >= 3 && !strcmp(argv[1], "mode")) {
        int m = sh_match(argv[2], modes, 4);
        uint32_t u = (uint32_t)m;
        int r = m < 0 ? -EINVAL : sh_dev_ioctl("/dev/usb", DYAD_O_RDWR, DYAD_USB_SET_MODE, &u);
        if (r < 0) sh_err("usb", r); else sh_puts("ok\n");
        return;
    }
    struct dyad_usb_state st;
    int r = sh_dev_ioctl("/dev/usb", DYAD_O_RDONLY, DYAD_USB_GET_STATE, &st);
    if (r < 0) sh_err("usb", r);
    else sh_printf("mode=%u host=%u rx=%u tx=%u\n", st.mode, st.host_connected, (unsigned)st.rx_bytes, (unsigned)st.tx_bytes);
}

static void cmd_efuse(int argc, char *argv[])
{
    (void)argc; (void)argv;
    struct dyad_efuse_info ei;
    int r = sh_dev_ioctl("/dev/efuse", DYAD_O_RDONLY, DYAD_EFUSE_INFO, &ei);
    if (r < 0) { sh_err("efuse", r); return; }
    sh_printf("mac=%02x:%02x:%02x:%02x:%02x:%02x secure_boot=%u flash_crypt=%u dis=[j:%u o:%u d:%u s:%u]\n",
              ei.mac[0], ei.mac[1], ei.mac[2], ei.mac[3], ei.mac[4], ei.mac[5],
              ei.secure_boot, ei.flash_crypt_cnt,
              ei.dis_usb_jtag, ei.dis_usb_otg, ei.dis_download_mode, ei.secure_download);
}

static void cmd_dsp(int argc, char *argv[])
{
    if (argc > 1 && !strcmp(argv[1], "bench")) {
        struct dyad_dsp_bench b;
        int r = sh_dev_ioctl("/dev/dsp", DYAD_O_RDONLY, DYAD_DSP_BENCH, &b);
        if (r < 0) sh_err("dsp", r);
        else sh_printf("ext_mask=0x%x pie=%u fpu=%u out=%d\n",
                       (unsigned)b.ext_mask, (unsigned)b.cycles_pie, (unsigned)b.cycles_fpu, (int)b.sample_out);
        return;
    }
    struct dyad_dsp_info di;
    int r = sh_dev_ioctl("/dev/dsp", DYAD_O_RDONLY, DYAD_DSP_SELFTEST, &di);
    if (r < 0) sh_err("dsp", r);
    else sh_printf("pie=%u fpu=%u %ux%u selftest=0x%x ccount=%u\n",
                   di.has_pie, di.has_fpu, di.vec_regs, di.vec_bits,
                   (unsigned)di.selftest_ok, (unsigned)di.ccount);
}

static void cmd_dbg(int argc, char *argv[]) { (void)argc; (void)argv; sh_dev_cat("/dev/debug"); }

static void cmd_cache(int argc, char *argv[])
{
    (void)argc; (void)argv;
    struct dyad_cache_info ci;
    int r = sh_dev_ioctl("/dev/cache", DYAD_O_RDONLY, DYAD_CACHE_INFO, &ci);
    if (r < 0) sh_err("cache", r);
    else sh_printf("icache_line=%uB dcache_line=%uB locked=%uB\n",
                   (unsigned)ci.icache_line, (unsigned)ci.dcache_line, (unsigned)ci.locked_bytes);
}

static void cmd_wdt(int argc, char *argv[])
{
    if (argc > 1 && !strcmp(argv[1], "feed")) {
        int r = sh_dev_ioctl("/dev/wdt", DYAD_O_RDWR, DYAD_WDT_FEED, NULL);
        if (r < 0) sh_err("wdt", r); else sh_puts("ok\n");
        return;
    }
    if (argc > 1 && !strcmp(argv[1], "on")) {
        uint32_t ms = CONFIG_WDT_TIMEOUT_MS;
        if ((argc > 2 && sh_parse_u32(argv[2], &ms)) || ms < 1000u) { sh_err("wdt", -EINVAL); return; }
        wdt_enable_rwdt(ms);
        sh_printf("rwdt enabled (%ums)\n", (unsigned)ms);
        return;
    }
    if (argc > 1 && !strcmp(argv[1], "off")) {
        wdt_disable_rwdt();
        sh_puts("rwdt disabled\n");
        return;
    }
    struct dyad_wdt_info wi;
    int r = sh_dev_ioctl("/dev/wdt", DYAD_O_RDONLY, DYAD_WDT_GET_INFO, &wi);
    if (r < 0) sh_err("wdt", r);
    else sh_printf("mwdt0=%u mwdt1=%u rwdt=%u swd=%u feeds=%u\n",
                   wi.mwdt0_en, wi.mwdt1_en, wi.rwdt_en, wi.swd_en, (unsigned)wi.feed_count);
}

static void cmd_bootinfo(int argc, char *argv[])
{
    (void)argc; (void)argv;
    sh_printf("kernel=0x%06x stage0=%u reset=%u flags=0x%x%s%s\n",
              (unsigned)g_boot_info.kernel_addr,
              (unsigned)g_boot_info.stage0_version,
              (unsigned)g_boot_info.reset_reason,
              (unsigned)g_boot_info.flags,
              (g_boot_info.flags & BOOTF_SAFE_MODE) ? " safe_mode" : "",
              CONFIG_ALLOW_UNSIGNED_APPS ? " unsigned_apps" : "");
}

static void cmd_autostart(int argc, char *argv[])
{
    const char *path = (argc > 1) ? argv[1] : "/etc/autostart";
    int r = autostart_run(path);
    if (r == -ENOENT) sh_printf("%s: not present\n", path);
    else if (r < 0) sh_err("autostart", r);
    else sh_printf("autostart: launched %d entr%s\n", r, r == 1 ? "y" : "ies");
}

static void cmd_pin(int argc, char *argv[])
{
    (void)argc; (void)argv;
    sh_dev_cat("/dev/gpio_info");
}

static void cmd_adc(int argc, char *argv[])
{
    uint32_t unit = 1, ch = 0, atten = 3;
    if (argc < 3 || sh_parse_u32(argv[1], &unit) || sh_parse_u32(argv[2], &ch) ||
        (argc > 3 && sh_parse_u32(argv[3], &atten)) || (unit != 1 && unit != 2) ||
        ch > 9 || atten > 3) {
        sh_err("adc", -EINVAL);
        return;
    }
    struct dyad_adc_req req = { .channel = (uint8_t)ch, .atten = (uint8_t)atten };
    const char *path = (unit == 1) ? "/dev/adc1" : "/dev/adc2";
    int r = sh_dev_ioctl(path, DYAD_O_RDONLY, DYAD_ADC_READ, &req);
    if (r < 0) sh_err("adc", r);
    else sh_printf("%s ch%u atten=%u raw=%u mv=%u\n", path, (unsigned)ch, (unsigned)atten,
                   (unsigned)req.raw, (unsigned)req.mv);
}

static void cmd_i2c(int argc, char *argv[])
{
    if (argc < 3 || strcmp(argv[1], "scan") != 0) { sh_err("i2c", -EINVAL); return; }
    uint32_t bus = 0, sda = 0, scl = 0;
    if (sh_parse_u32(argv[2], &bus) || bus > 1) { sh_err("i2c", -EINVAL); return; }
    char path[16];
    snprintf(path, sizeof(path), "/dev/i2c%u", (unsigned)bus);
    int fd = vfs_open(path, DYAD_O_RDWR, 0);
    if (fd < 0) { sh_err("i2c", fd); return; }
    bool configured = false;
    if (argc >= 5) {
        if (sh_parse_u32(argv[3], &sda) || sh_parse_u32(argv[4], &scl) || sda > 48 || scl > 48) {
            vfs_close(fd);
            sh_err("i2c", -EINVAL);
            return;
        }
        struct dyad_i2c_cfg cfg = { .freq_hz = 100000u, .sda_pin = (uint8_t)sda, .scl_pin = (uint8_t)scl };
        int cr = vfs_ioctl(fd, DYAD_I2C_SET_CFG, &cfg);
        if (cr < 0) { vfs_close(fd); sh_err("i2c", cr); return; }
        configured = true;
    }
    int found = 0;
    for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
        struct dyad_i2c_xfer x;
        memset(&x, 0, sizeof(x));
        x.addr = addr;
        x.tx_len = 1;
        x.tx[0] = 0;
        if (vfs_ioctl(fd, DYAD_I2C_XFER, &x) == 0) {
            sh_printf("0x%02x ", (unsigned)addr);
            found++;
        }
    }
    sh_printf("(%d found)\n", found);
    if (configured) {
        struct dyad_i2c_cfg off = { 0 };
        vfs_ioctl(fd, DYAD_I2C_SET_CFG, &off);
    }
    vfs_close(fd);
}

static void cmd_selftest(int argc, char *argv[])
{
    (void)argc; (void)argv;
    int fails = 0;
    struct dyad_dsp_info di;
    int r = sh_dev_ioctl("/dev/dsp", DYAD_O_RDONLY, DYAD_DSP_SELFTEST, &di);
    bool dsp_ok = r == 0 && (di.selftest_ok & 7u) == 7u;
    sh_printf("dsp: %s (ok=0x%x)\n", dsp_ok ? "PASS" : "FAIL", r == 0 ? (unsigned)di.selftest_ok : 0u);
    if (!dsp_ok) fails++;

    struct dyad_cache_info ci;
    r = sh_dev_ioctl("/dev/cache", DYAD_O_RDONLY, DYAD_CACHE_INFO, &ci);
    sh_printf("cache: %s (ic=%u dc=%u)\n", r == 0 ? "PASS" : "FAIL",
              r == 0 ? (unsigned)ci.icache_line : 0u, r == 0 ? (unsigned)ci.dcache_line : 0u);
    if (r < 0) fails++;

    int rfd = vfs_open("/dev/urandom", DYAD_O_RDONLY, 0);
    uint8_t rnd[16];
    ssize_t rn = rfd >= 0 ? vfs_read(rfd, rnd, sizeof(rnd)) : -1;
    if (rfd >= 0) vfs_close(rfd);
    sh_printf("rng: %s (%dB)\n", rn == (ssize_t)sizeof(rnd) ? "PASS" : "FAIL", (int)rn);
    if (rn != (ssize_t)sizeof(rnd)) fails++;

    ktime_t t0 = ktime_get_us();
    udelay(200);
    ktime_t dt = ktime_get_us() - t0;
    sh_printf("timer: %s (dt=%lldus)\n", dt >= 100 ? "PASS" : "FAIL", (long long)dt);
    if (dt < 100) fails++;

    struct dyad_heap_stats hi;
    heap_stats(MEM_INTERNAL, &hi);
    bool hok = hi.total_bytes > 0 && hi.free_bytes > 0 && hi.invalid_frees == 0 && hi.double_frees == 0;
    sh_printf("heap: %s (free=%u/%u inv=%u dup=%u)\n", hok ? "PASS" : "FAIL",
              (unsigned)hi.free_bytes, (unsigned)hi.total_bytes,
              (unsigned)hi.invalid_frees, (unsigned)hi.double_frees);
    if (!hok) fails++;

    struct dyad_slab_class_stat sc[8];
    size_t nsc = slab_stats(sc, ARRAY_SIZE(sc));
    sh_printf("slab: %s (classes=%u)\n", nsc > 0 ? "PASS" : "FAIL", (unsigned)nsc);
    if (!nsc) fails++;

    struct dyad_wdt_info wi;
    r = sh_dev_ioctl("/dev/wdt", DYAD_O_RDONLY, DYAD_WDT_GET_INFO, &wi);
    sh_printf("wdt: %s (feeds=%u)\n", r == 0 ? "PASS" : "FAIL", r == 0 ? (unsigned)wi.feed_count : 0u);
    if (r < 0) fails++;

    struct dyad_thermal th = {0};
    r = thermal_get(&th);
    if (r == 0)
        sh_printf("thermal: PASS (%d.%dC)\n",
                  th.temp_c10 / 10, (th.temp_c10 < 0 ? -th.temp_c10 : th.temp_c10) % 10);
    else {
        sh_printf("thermal: FAIL (%d)\n", r);
        fails++;
    }

    sh_printf("selftest: %s (fails=%d)\n", fails == 0 ? "PASS" : "FAIL", fails);
}

static void cmd_timer(int argc, char *argv[])
{
    uint32_t idx = 0;
    if (argc >= 3 && !strcmp(argv[1], "gpt")) {
        if (sh_parse_u32(argv[2], &idx) || idx > 3) { sh_err("timer", -EINVAL); return; }
        char p[20];
        snprintf(p, sizeof(p), "/dev/gptimer%u", (unsigned)idx);
        struct dyad_gptimer_val v;
        int r = sh_dev_ioctl(p, DYAD_O_RDONLY, DYAD_GPT_GET_VAL, &v);
        if (r < 0) sh_err("timer", r);
        else sh_printf("%s: %llu alarm=%u\n", p, (unsigned long long)v.count, v.alarm_fired);
        return;
    }
    char buf[512];
    int n = hrtimer_format(buf, sizeof(buf));
    sh_printf("now=%llu us tick_hz=%u\n", (unsigned long long)ktime_get_us(), (unsigned)CONFIG_TICK_HZ);
    if (n > 0) sh_write(buf, (size_t)n);
}

static void cmd_crash(int argc, char *argv[])
{
    if (argc >= 2 && !strcmp(argv[1], "clear")) {
        crash_dump_clear();
        sh_puts("cleared\n");
        return;
    }
    char buf[512];
    int n = crash_dump_format(buf, sizeof(buf));
    if (n > 0) sh_write(buf, (size_t)n);
    else sh_err("crash", n);
}

static void cmd_reboot(int argc, char *argv[])
{
    (void)argc; (void)argv;
    sh_puts("rebooting...\n");
    mdelay(50);
    host_reboot();
}

static void sh_fmt_cmd(int (*fn)(char *, size_t))
{
    char *buf = kmalloc(1536, MEM_KERNEL);
    if (!buf) { sh_err("mem", -ENOMEM); return; }
    int n = fn(buf, 1536);
    if (n > 0) sh_write(buf, (size_t)n);
    kfree(buf);
}

static void cmd_trace(int argc, char *argv[])
{
    if (argc >= 2 && !strcmp(argv[1], "clear")) { trace_clear(); sh_puts("cleared\n"); return; }
    if (argc >= 2 && !strcmp(argv[1], "on")) { trace_enable(true); sh_puts("trace on\n"); return; }
    if (argc >= 2 && !strcmp(argv[1], "off")) { trace_enable(false); sh_puts("trace off\n"); return; }
    sh_fmt_cmd(trace_format);
}
static void cmd_irq(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(irq_format_stats); }
static void cmd_dma(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(gdma_format_stats); }
static void cmd_accel(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(accel_format); }
static void cmd_rgroup(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(rgroup_format); }
static void cmd_qos(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(qos_format); }
static void cmd_sched(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(sched_format_stats); }
extern int mm_format_zones(char *buf, size_t n);
static void cmd_lock(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(lock_prof_format); }
static void cmd_blk(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(blk_format); }
static void cmd_ipc(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(ipc_format); }
static void cmd_devices(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(dm_format_devices); }
static void cmd_zones(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(mm_format_zones); }
static void cmd_mounts(int argc, char *argv[]) { (void)argc; (void)argv; sh_fmt_cmd(vfs_mounts_format); }

static void cmd_sleep(int argc, char *argv[])
{
    uint32_t ms = 100;
    if (argc >= 3) (void)sh_parse_u32(argv[2], &ms);
    if (argc >= 2 && !strcmp(argv[1], "light")) {
        int r = power_enter_sleep(CSTATE_C6, ms * 1000u);
        if (r < 0) sh_err("sleep", r); else sh_puts("woke from light sleep\n");
    } else if (argc >= 2 && !strcmp(argv[1], "deep")) {
        int r = power_enter_sleep(CSTATE_C8, ms * 1000u);
        if (r < 0) sh_err("sleep", r);
    } else {
        sh_puts("usage: sleep light|deep [ms]\n");
    }
}

static void cmd_perf(int argc, char *argv[])
{
    (void)argc; (void)argv;
    extern uint32_t perf_read_ccount(void);
    sh_printf("ccount=%u mhz=%u load0=%u%% load1=%u%%\n",
              (unsigned)perf_read_ccount(), (unsigned)power_get_cpu_mhz(),
              sched_cpu_load(0), sched_cpu_load(1));
    sh_fmt_cmd(power_format);
}

static void cmd_bench(int argc, char *argv[])
{
    bool run_core = true, run_hw = true;
    int start = 1;
    if (argc >= 2 && !strcmp(argv[1], "core")) { run_hw = false; start = 2; }
    else if (argc >= 2 && !strcmp(argv[1], "hw")) { run_core = false; start = 2; }
    char *sub[SH_ARGS_MAX];
    if (run_core) {
        int n = 2;
        sub[0] = "exec";
        sub[1] = "/bin/dyad_bench.elf";
        for (int i = start; i < argc && n < SH_ARGS_MAX; i++) sub[n++] = argv[i];
        cmd_exec(n, sub);
    }
    if (run_hw) {
        int n = 2;
        sub[0] = "exec";
        sub[1] = "/bin/dyad_bench_hw.elf";
        for (int i = start; i < argc && n < SH_ARGS_MAX; i++) sub[n++] = argv[i];
        cmd_exec(n, sub);
    }
}

static void cmd_update(int argc, char *argv[])
{
    extern int update_kernel_from_file(const char *path, bool confirmed);
    extern int update_stage0_from_file(const char *path, bool confirmed);
    if (argc < 3) {
        sh_puts("usage: update kernel <path> --confirm | update stage0 <path> --confirm\n");
        return;
    }
    if (!strcmp(argv[1], "kernel")) {
        bool confirm = (argc >= 4 && !strcmp(argv[3], "--confirm"));
        if (!confirm) {
            sh_puts("pass --confirm to overwrite kernel at 0x010000 and reboot\n");
            return;
        }
        int r = update_kernel_from_file(argv[2], true);
        if (r < 0) sh_err("update", r);
        return;
    }
    if (!strcmp(argv[1], "stage0")) {
        bool confirm = (argc >= 4 && !strcmp(argv[3], "--confirm"));
        if (!confirm) {
            sh_puts("pass --confirm to overwrite stage0 at 0x0\n");
            return;
        }
        int r = update_stage0_from_file(argv[2], true);
        if (r < 0) sh_err("update", r);
        else sh_puts("stage0 updated and verified; run 'reboot'\n");
        return;
    }
    sh_err("update", -EINVAL);
}

struct sh_cmd { const char *name; void (*fn)(int, char **); };

static const struct sh_cmd sh_cmds[] = {
    { "help", cmd_help }, { "clear", cmd_clear }, { "uname", cmd_uname },
    { "uptime", cmd_uptime }, { "mem", cmd_mem }, { "free", cmd_mem },
    { "df", cmd_df }, { "ps", cmd_ps }, { "log", cmd_log },
    { "trace", cmd_trace }, { "irq", cmd_irq }, { "dma", cmd_dma },
    { "accel", cmd_accel }, { "rgroup", cmd_rgroup }, { "qos", cmd_qos },
    { "sched", cmd_sched }, { "lock", cmd_lock }, { "blk", cmd_blk },
    { "ipc", cmd_ipc }, { "zones", cmd_zones }, { "mounts", cmd_mounts },
    { "devices", cmd_devices }, { "perf", cmd_perf }, { "sleep", cmd_sleep },
    { "dev", cmd_dev }, { "crash", cmd_crash }, { "bootinfo", cmd_bootinfo },
    { "autostart", cmd_autostart },
    { "update", cmd_update }, { "bench", cmd_bench },
    { "selftest", cmd_selftest }, { "pin", cmd_pin },
    { "pwd", cmd_pwd }, { "cd", cmd_cd }, { "ls", cmd_ls },
    { "cat", cmd_cat }, { "echo", cmd_echo }, { "touch", cmd_touch },
    { "cp", cmd_cp }, { "mv", cmd_fsop }, { "rm", cmd_fsop },
    { "mkdir", cmd_fsop }, { "rmdir", cmd_fsop }, { "stat", cmd_stat },
    { "hexdump", cmd_hexdump }, { "exec", cmd_exec }, { "run", cmd_exec },
    { "kill", cmd_kill }, { "pm", cmd_pm },
    { "gpio", cmd_gpio }, { "led", cmd_led }, { "btn", cmd_btn },
    { "temp", cmd_temp }, { "rng", cmd_rng }, { "radio", cmd_radio },
    { "usb", cmd_usb }, { "efuse", cmd_efuse }, { "dsp", cmd_dsp },
    { "dbg", cmd_dbg }, { "cache", cmd_cache }, { "wdt", cmd_wdt },
    { "timer", cmd_timer }, { "adc", cmd_adc }, { "i2c", cmd_i2c },
    { "reboot", cmd_reboot },
};

static void shell_exec_line(char *line)
{
    char *argv[SH_ARGS_MAX];
    int argc = 0;
    for (char *p = line; *p && argc < SH_ARGS_MAX; ) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char q = (*p == '\'' || *p == '"') ? *p++ : 0;
        argv[argc++] = p;
        char *o = p;
        while (*p && (q ? *p != q : (*p != ' ' && *p != '\t'))) *o++ = *p++;
        if (*p) p++;
        *o = '\0';
    }
    if (!argc) return;
    for (size_t i = 0; i < sizeof(sh_cmds) / sizeof(sh_cmds[0]); i++) {
        if (!strcmp(argv[0], sh_cmds[i].name)) { sh_cmds[i].fn(argc, argv); return; }
    }
    sh_printf("%s: unknown\n", argv[0]);
}

void shell_init(void)
{
    memset(sh_line, 0, sizeof(sh_line));
    sh_len[0] = sh_len[1] = sh_echo_pos[0] = sh_echo_pos[1] = 0;
    sh_overflow[0] = sh_overflow[1] = false;
    sh_last_cr[0] = sh_last_cr[1] = false;
}

void shell_flush_input(bool uart)
{
    int idx = uart ? 1 : 0;
    sh_uart = uart;
    if (sh_echo_pos[idx] < sh_len[idx]) {
        sh_write(sh_line[idx] + sh_echo_pos[idx], sh_len[idx] - sh_echo_pos[idx]);
        sh_echo_pos[idx] = sh_len[idx];
    }
}

void shell_input_byte(bool uart, int ch)
{
    int idx = uart ? 1 : 0;
    sh_uart = uart;
    if (ch == '\n' && sh_last_cr[idx]) { sh_last_cr[idx] = false; return; }
    sh_last_cr[idx] = (ch == '\r');
    if (ch == '\r' || ch == '\n') {
        shell_flush_input(uart);
        sh_puts("\n");
        sh_line[idx][sh_len[idx]] = '\0';
        sh_len[idx] = sh_echo_pos[idx] = 0;
        if (sh_overflow[idx]) sh_puts("command line too long\n");
        else shell_exec_line(sh_line[idx]);
        sh_overflow[idx] = false;
        sh_prompt();
    } else if (ch == 0x03) {
        shell_flush_input(uart);
        sh_len[idx] = sh_echo_pos[idx] = 0;
        sh_overflow[idx] = false;
        sh_puts("^C\n");
        sh_prompt();
    } else if (ch == '\b' || ch == 0x7f) {
        if (!sh_overflow[idx] && sh_len[idx]) {
            shell_flush_input(uart);
            sh_echo_pos[idx] = --sh_len[idx];
            sh_puts("\b \b");
        }
    } else if (ch >= 0x20 && ch <= 0x7e && !sh_overflow[idx]) {
        if (sh_len[idx] < SH_LINE_MAX - 1) sh_line[idx][sh_len[idx]++] = (char)ch;
        else { sh_overflow[idx] = true; shell_flush_input(uart); sh_puts("\a"); }
    }
}
