/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_SEC_POLICY_H
#define DYAD_SEC_POLICY_H

#include <dyad/kernel.h>

#define DYAD_CAP_IO     BIT(0)
#define DYAD_CAP_NET    BIT(1)
#define DYAD_CAP_CRYPTO BIT(2)
#define DYAD_CAP_DMA    BIT(3)
#define DYAD_CAP_POWER  BIT(4)
#define DYAD_CAP_ADMIN  BIT(5)
#define DYAD_CAP_DEBUG  BIT(6)
#define DYAD_CAP_ALL    0x7fu

#define DYAD_MAC_R      BIT(0)
#define DYAD_MAC_W      BIT(1)
#define DYAD_MAC_X      BIT(2)

#define DYAD_NS_PID     BIT(0)
#define DYAD_NS_IPC     BIT(1)
#define DYAD_NS_FS      BIT(2)
#define DYAD_NS_DEV     BIT(3)

void sec_init(void);
void sec_release_pid(int pid);
int  sec_set_caps(int pid, uint32_t caps);
bool sec_has_cap(int pid, uint32_t cap);
int  sec_transfer_cap(int from_pid, int to_pid, uint32_t cap);

int  sec_syscall_allow_all(int pid);
int  sec_syscall_set(int pid, uint32_t sys_nr, bool allow);
bool sec_syscall_allowed(int pid, uint32_t sys_nr);

uint32_t sec_path_tag(const char *path);
int  sec_mac_set(int pid, uint32_t obj_tag, uint8_t rights);
bool sec_mac_check(int pid, uint32_t obj_tag, uint8_t need);

int  sec_ns_assign(int pid, uint32_t ns_id, uint32_t ns_mask);
bool sec_ns_visible(int src_pid, int dst_pid, uint32_t ns_bit);

void sec_audit_log(int pid, uint32_t action, int result);
uint32_t sec_audit_count(void);

/* Lightweight kernel PTY & virtual console multiplexer */
int  pty_open(void);
int  pty_write(int id, const void *buf, size_t len);
int  pty_read(int id, void *buf, size_t len);
void pty_close(int id);
int  vcon_switch(int idx);
int  vcon_active(void);

#endif
