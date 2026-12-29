/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <dyad/kernel.h>
#include <uapi/dyad/ioctl.h>

bool usb_otg_active(void);
void usb_otg_poll(void);
int usb_otg_events(int events);
int usb_otg_set_mode(uint32_t mode);
bool usb_otg_state(struct dyad_usb_state *state);
ssize_t usb_otg_read(void *buf, size_t len);
ssize_t usb_otg_write(const void *buf, size_t len);
int usb_host_init_mode(void);
void usb_host_stop_mode(void);
int usb_otg_set_role(uint32_t role);
uint32_t usb_otg_get_role(void);
int usb_host_get_info(struct dyad_usb_host_dev *out);
