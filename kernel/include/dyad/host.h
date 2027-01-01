/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_HOST_H
#define DYAD_HOST_H

#include <dyad/kernel.h>

/* Host-to-device framed protocol over USB Serial/JTAG CDC and UART0:
 * [0xA5, 0x5A, cmd, flags, len_le16, payload..., crc16_le] */
#define HOST_MAGIC0 0xA5u
#define HOST_MAGIC1 0x5Au
#define HOST_FRAME_MAX 1548u
#define HOST_PAYLOAD_MAX (HOST_FRAME_MAX - 8u)

enum host_cmd {
    HC_PING        = 0x01,
    HC_SYSINFO     = 0x02,
    HC_NODEINFO    = 0x03,
    HC_MEMINFO     = 0x04,
    HC_LOG_READ    = 0x05,
    HC_REBOOT      = 0x06,
    HC_POWER_CTL   = 0x07,
    HC_USB_STATE   = 0x08,
    HC_USB_MODE    = 0x09,
    HC_PM_STATE    = 0x0a,
    HC_PM_POLICY   = 0x0b,
    HC_PM_DELAY    = 0x0c,
    HC_CRASH       = 0x0d,
    HC_FS_OPEN     = 0x10,
    HC_FS_READ     = 0x11, /* Request: fd i32, count u16 LE. Reply: data or empty at EOF. */
    HC_FS_WRITE    = 0x12,
    HC_FS_CLOSE    = 0x13,
    HC_FS_LIST     = 0x14,
    HC_FS_UNLINK   = 0x15,
    HC_FS_MKDIR    = 0x16,
    HC_FS_STATFS   = 0x17,
    HC_FS_RENAME   = 0x18, /* Request: old path, NUL, new path. */
    HC_EXEC        = 0x20,
    HC_WAITPID     = 0x21,
    HC_KILL        = 0x22,
    HC_EXEC_PEER   = 0x23,
    HC_EXEC_AUTO   = 0x24,
    HC_EXEC_MIGRATABLE = 0x25,
    HC_EXEC_PROTECTED = 0x26,
    HC_OTA_BEGIN   = 0x30,
    HC_OTA_CHUNK   = 0x31,
    HC_OTA_COMMIT  = 0x32,
    HC_OTA_ABORT   = 0x33,
    HC_LINK_STATS  = 0x40,
    HC_CONSOLE_OUT = 0x50,
    HC_CONSOLE_IN  = 0x51,
};

#define HOST_FLAG_RESP 0x80u
#define HOST_FLAG_ERR  0x40u

size_t uart0_read_buf(uint8_t *buf, size_t n);
size_t usb_cdc_read_buf(uint8_t *buf, size_t n);
int uart0_read_byte(void);
int usb_cdc_read_byte(void);

void host_init(void);
void host_send_console(const char *data, size_t len);
void host_poll(void);

#endif
