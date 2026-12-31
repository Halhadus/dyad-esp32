/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>

/* Force an executed function into a later IRAM slot. */
__asm__(".pushsection .text.arena_probe_tail,\"ax\"\n"
        ".space 0x4000\n.align 4\n.global arena_probe_tail\n"
        ".type arena_probe_tail,@function\narena_probe_tail:\n"
        "entry a1, 32\nmovi a2, 73\nretw\n"
        ".size arena_probe_tail, .-arena_probe_tail\n.popsection\n");
extern int arena_probe_tail(void);
static volatile unsigned char data[12u * 1024u];

int main(void)
{
    volatile unsigned char stack[6u * 1024u];
    if (arena_probe_tail() != 73) return 1;
    for (unsigned i = 0; i < sizeof(data); i++) {
        if (data[i]) return 2;
        data[i] = (unsigned char)(i ^ (i >> 8));
    }
    for (unsigned i = 0; i < sizeof(stack); i++) stack[i] = (unsigned char)(i ^ (i >> 8));
    for (unsigned i = 0; i < sizeof(data); i++)
        if (data[i] != (unsigned char)(i ^ (i >> 8))) return 3;
    for (unsigned i = 0; i < sizeof(stack); i++)
        if (stack[i] != (unsigned char)(i ^ (i >> 8))) return 4;
    if (dyad_klog(DYAD_LOG_INFO, "large arena: text, data and stack OK") < 0) return 5;
    return 0;
}
