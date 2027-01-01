/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/host.h>
#include <dyad/vfs.h>
#include <dyad/proc.h>
#include <dyad/mm.h>
#include <dyad/power.h>
#include <dyad/time.h>
#include <dyad/sched.h>
#include <dyad/shell.h>
#include "otg.h"

extern int usb_cdc_write(const char *s, size_t n);
extern void dyad_reset(void);
extern int uart0_write_bytes(const char *s, size_t n, bool raw);
extern unsigned smp_online_count(void);

static size_t log_cursor[2];
static bool reply_uart;
static uint8_t response[HOST_FRAME_MAX];

static void send_resp(uint8_t cmd, bool err, const void *payload, uint16_t len)
{
    if (len > sizeof(response) - 8) return;
    response[0] = HOST_MAGIC0;
    response[1] = HOST_MAGIC1;
    response[2] = cmd;
    response[3] = HOST_FLAG_RESP | (err ? HOST_FLAG_ERR : 0);
    response[4] = (uint8_t)len;
    response[5] = (uint8_t)(len >> 8);
    if (len && payload != response + 6) memcpy(response + 6, payload, len);
    uint16_t crc = crc16_ccitt(0, response, 6 + len);
    response[6 + len] = (uint8_t)crc;
    response[7 + len] = (uint8_t)(crc >> 8);
    size_t total = 8u + len, off = 0;
    for (unsigned tries = 0; off < total && tries < 2000u; tries++) {
        /* UART polling masks local interrupts. Release the lock between bursts. */
        int w = reply_uart
            ? uart0_write_bytes((const char *)response + off, MIN(total - off, 32u), true)
            : usb_cdc_write((const char *)response + off, total - off);
        if (w > 0) off += (size_t)w;
        else udelay(50);
    }
}

static bool decode_path(char path[96], const uint8_t *data, size_t len)
{
    if (!len || len >= 96 || strnlen((const char *)data, len) != len) return false;
    memcpy(path, data, len);
    path[len] = '\0';
    return true;
}

static void handle_cmd(uint8_t cmd, const uint8_t *p, uint16_t len)
{
    switch (cmd) {
    case HC_PING:
        send_resp(cmd, false, "PONG", 4);
        break;
    case HC_SYSINFO: {
        struct dyad_sysinfo si;
        memset(&si, 0, sizeof(si));
        strlcpy(si.kernel, DYAD_NAME, sizeof(si.kernel));
        strlcpy(si.version, DYAD_VERSION, sizeof(si.version));
        strlcpy(si.build, __DATE__, sizeof(si.build));
        si.cpus = (uint8_t)smp_online_count();
        si.secure = (uint8_t)((g_boot_info.flags & BOOTF_SECURE_BOOT ? 1 : 0) |
                              (g_boot_info.flags & BOOTF_FLASH_ENC ? 2 : 0));
        si.nprocs = (uint16_t)proc_count();
        si.cpu_mhz = (uint16_t)power_get_cpu_mhz();
        si.temp_c10 = thermal_last_c10();
        si.load_pct[0] = sched_cpu_load(0);
        si.load_pct[1] = sched_cpu_load(1);
        si.cstate = power_last_cstate();
        si.uptime_ms = (uint32_t)ktime_get_ms();
        send_resp(cmd, false, &si, sizeof(si));
        break;
    }
    case HC_MEMINFO: {
        struct dyad_meminfo mi;
        memset(&mi, 0, sizeof(mi));
        mi.internal_total = (uint32_t)heap_total_bytes(MEM_INTERNAL);
        mi.internal_free = (uint32_t)heap_free_bytes(MEM_INTERNAL);
        mi.psram_total = (uint32_t)heap_total_bytes(MEM_PSRAM);
        mi.psram_free = (uint32_t)heap_free_bytes(MEM_PSRAM);
        send_resp(cmd, false, &mi, sizeof(mi));
        break;
    }
    case HC_LOG_READ: {
        size_t n = klog_read(&log_cursor[reply_uart], (char *)response + 6, HOST_PAYLOAD_MAX);
        send_resp(cmd, false, response + 6, (uint16_t)n);
        break;
    }
    case HC_USB_STATE: {
        struct dyad_usb_state state;
        int32_t r = -EINVAL;
        if (len == 0) {
            int fd = vfs_open("/dev/usb", DYAD_O_RDONLY, 0);
            r = fd;
            if (fd >= 0) {
                r = vfs_ioctl(fd, DYAD_USB_GET_STATE, &state);
                vfs_close(fd);
            }
        }
        if (r < 0) send_resp(cmd, true, &r, sizeof(r));
        else send_resp(cmd, false, &state, sizeof(state));
        break;
    }
    case HC_USB_MODE: {
        int32_t r = len != 1 ? -EINVAL : !reply_uart ? -EBUSY : usb_otg_set_mode(p[0]);
        send_resp(cmd, r < 0, &r, sizeof(r));
        break;
    }
    case HC_PM_STATE: {
        struct dyad_pm_state state;
        int32_t result = -EINVAL;
        if (len) send_resp(cmd, true, &result, sizeof(result));
        else {
            power_snapshot(&state);
            send_resp(cmd, false, &state, sizeof(state));
        }
        break;
    }
    case HC_PM_POLICY: {
        int32_t result = len == 2 ? pm_runtime_policy(p[0], p[1]) : -EINVAL;
        send_resp(cmd, result < 0, &result, sizeof(result));
        break;
    }
    case HC_PM_DELAY: {
        uint32_t delay = 0;
        if (len == 4) memcpy(&delay, p, 4);
        int32_t result = len == 4 ? pm_runtime_delay(delay) : -EINVAL;
        send_resp(cmd, result < 0, &result, sizeof(result));
        break;
    }
    case HC_CRASH: {
        int n = crash_dump_format((char *)response + 6, sizeof(response) - 8);
        if (n < 0) send_resp(cmd, true, &n, sizeof(n));
        else send_resp(cmd, false, response + 6, (uint16_t)n);
        break;
    }
    case HC_REBOOT:
        send_resp(cmd, false, NULL, 0);
        mdelay(50);
        dyad_reset();
        break;
    case HC_EXEC:
    case HC_EXEC_PROTECTED: {
        char path[96];
        if (!decode_path(path, p, len)) { send_resp(cmd, true, NULL, 0); break; }
        struct dyad_spawn_attr attr = {0};
        if (cmd == HC_EXEC_PROTECTED) attr.flags = DYAD_SPAWN_PROTECTED;
        int pid = exec_spawn(path, NULL, NULL, &attr);
        send_resp(cmd, pid < 0, &pid, sizeof(pid));
        break;
    }
    case HC_WAITPID: {
        if (len != 4) { send_resp(cmd, true, NULL, 0); break; }
        int pid, result[2] = {0, 0};
        memcpy(&pid, p, 4);
        result[0] = proc_waitpid(pid, &result[1], DYAD_WAIT_NOHANG);
        send_resp(cmd, result[0] < 0, result, result[0] < 0 ? 4 : 8);
        break;
    }
    case HC_FS_OPEN: {
        if (len < 5) { send_resp(cmd, true, NULL, 0); break; }
        int32_t flags; memcpy(&flags, p, 4);
        if ((flags & DYAD_O_ACCMODE) == 3) {
            int32_t r = -EINVAL;
            send_resp(cmd, true, &r, sizeof(r));
            break;
        }
        char path[96];
        if (!decode_path(path, p + 4, len - 4u)) { send_resp(cmd, true, NULL, 0); break; }
        int fd = vfs_open(path, flags, 0644);
        send_resp(cmd, fd < 0, &fd, sizeof(fd));
        break;
    }
    case HC_FS_READ: {
        if (len != 6) { send_resp(cmd, true, NULL, 0); break; }
        int32_t fd; memcpy(&fd, p, sizeof(fd));
        uint16_t n = p[4] | ((uint16_t)p[5] << 8);
        int32_t r = -EINVAL;
        if (n && n <= HOST_PAYLOAD_MAX) {
            struct dyad_stat st;
            r = vfs_fstat(fd, &st);
            if (r == 0) {
                if ((st.st_mode & DYAD_S_IFMT) == DYAD_S_IFREG) r = vfs_read(fd, response + 6, n);
                else r = -EOPNOTSUPP;
            }
        }
        if (r < 0) send_resp(cmd, true, &r, sizeof(r));
        else send_resp(cmd, false, response + 6, (uint16_t)r);
        break;
    }
    case HC_FS_WRITE: {
        if (len < 4) { send_resp(cmd, true, NULL, 0); break; }
        int32_t fd; memcpy(&fd, p, 4);
        int32_t wr = (int32_t)vfs_write(fd, p + 4, len - 4);
        send_resp(cmd, wr < 0, &wr, sizeof(wr));
        break;
    }
    case HC_FS_CLOSE: {
        if (len != 4) { send_resp(cmd, true, NULL, 0); break; }
        int32_t fd; memcpy(&fd, p, 4);
        int32_t r = vfs_close(fd);
        send_resp(cmd, r < 0, &r, sizeof(r));
        break;
    }
    case HC_FS_UNLINK: {
        char path[96];
        if (!decode_path(path, p, len)) { send_resp(cmd, true, NULL, 0); break; }
        int32_t r = vfs_unlink(path);
        send_resp(cmd, r < 0, &r, sizeof(r));
        break;
    }
    case HC_FS_RENAME: {
        char oldp[96], newp[96];
        size_t split = strnlen((const char *)p, len);
        int32_t r = -EINVAL;
        if (split < len && decode_path(oldp, p, split) &&
            decode_path(newp, p + split + 1u, len - split - 1u))
            r = vfs_rename(oldp, newp);
        send_resp(cmd, r < 0, &r, sizeof(r));
        break;
    }
    case HC_FS_STATFS: {
        char path[96];
        struct dyad_statfs st;
        int32_t r = decode_path(path, p, len) ? vfs_statfs(path, &st) : -EINVAL;
        if (r < 0) send_resp(cmd, true, &r, sizeof(r));
        else send_resp(cmd, false, &st, sizeof(st));
        break;
    }
    case HC_POWER_CTL: {
        if (len != 8) { send_resp(cmd, true, NULL, 0); break; }
        int32_t op; uint32_t arg;
        memcpy(&op, p, 4);
        memcpy(&arg, p + 4, 4);
        int32_t r = power_ctl(op, arg);
        send_resp(cmd, r < 0, &r, sizeof(r));
        break;
    }
    default:
        send_resp(cmd, true, NULL, 0);
        break;
    }
}

void host_init(void)
{
    shell_init();
}

void host_reboot(void)
{
    dyad_reset();
}

void host_send_console(const char *data, size_t len)
{
    (void)data; (void)len;
}

static bool bin_active[2];
static ktime_t bin_last_us[2];

extern bool uart0_is_app_owned(void);
extern bool usb_cdc_is_app_owned(void);

bool host_channel_is_binary(bool uart)
{
    int idx = uart ? 1 : 0;
    if (!bin_active[idx]) return false;
    if (ktime_get_us() - bin_last_us[idx] > 2000000LL) {
        bin_active[idx] = false;
        return false;
    }
    return true;
}

static void poll_channel(bool uart)
{
    if (uart ? uart0_is_app_owned() : usb_cdc_is_app_owned()) return;
    static uint8_t buffers[2][HOST_FRAME_MAX];
    static size_t positions[2];
    static ktime_t byte_last_us[2];
    uint8_t *buf = buffers[uart];
    size_t pos = positions[uart];
    int idx = uart ? 1 : 0;
    if (pos && ktime_get_us() - byte_last_us[idx] > 1000000LL) pos = 0;
    bool received = false;
    for (size_t budget = 0; budget < HOST_FRAME_MAX;) {
        /* Do not read ahead across a frame or shell command boundary. */
        if (pos >= 6) {
            size_t total = 8u + buf[4] + ((size_t)buf[5] << 8);
            size_t want = MIN(total - pos, HOST_FRAME_MAX - budget);
            size_t got = uart ? uart0_read_buf(buf + pos, want) : usb_cdc_read_buf(buf + pos, want);
            if (!got) break;
            received = true;
            pos += got;
            budget += got;
        } else {
            int c = uart ? uart0_read_byte() : usb_cdc_read_byte();
            if (c < 0) break;
            received = true;
            budget++;
            if (!pos && c != HOST_MAGIC0) {
                bin_active[idx] = false;
                shell_input_byte(uart, c);
                if (uart ? uart0_is_app_owned() : usb_cdc_is_app_owned()) break;
                continue;
            }
            if (pos == 1 && c != HOST_MAGIC1) {
                bin_active[idx] = false;
                if (c == HOST_MAGIC0) { shell_input_byte(uart, HOST_MAGIC0); pos = 1; continue; }
                pos = 0;
                shell_input_byte(uart, HOST_MAGIC0);
                shell_input_byte(uart, c);
                continue;
            }
            buf[pos++] = (uint8_t)c;
            if (pos < 6) continue;
            if ((size_t)(buf[4] | ((uint16_t)buf[5] << 8)) > sizeof(buffers[0]) - 8) {
                pos = 0;
                continue;
            }
        }
        uint16_t len = buf[4] | ((uint16_t)buf[5] << 8);
        if (pos != 8u + len) continue;
        uint16_t crc = buf[6 + len] | ((uint16_t)buf[7 + len] << 8);
        if (buf[3] == 0 && crc16_ccitt(0, buf, 6 + len) == crc) {
            shell_flush_input(uart);
            bin_active[idx] = true;
            bin_last_us[idx] = ktime_get_us();
            reply_uart = uart;
            handle_cmd(buf[2], buf + 6, len);
        }
        pos = 0;
        if (uart ? uart0_is_app_owned() : usb_cdc_is_app_owned()) break;
    }
    shell_flush_input(uart);
    if (pos && received) byte_last_us[idx] = ktime_get_us();
    positions[uart] = pos;
}

void host_poll(void)
{
    poll_channel(false);
    poll_channel(true);
}
