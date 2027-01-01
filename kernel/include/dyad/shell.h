/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_SHELL_H
#define DYAD_SHELL_H

#include <dyad/kernel.h>

void shell_init(void);
void shell_input_byte(bool uart, int ch);
void shell_flush_input(bool uart);

#endif
