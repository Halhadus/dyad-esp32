/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Static XIP: immutable RX/R segments in the authenticated image; optional
 * initialized data and BSS have an explicitly leased SRAM address. */
ENTRY(_start)
PHDRS
{
    text PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
}
SECTIONS
{
    . = xip_file_base + 0x06000000 + 0x100;
    .text : ALIGN(32) {
        KEEP(*(.entry.literal .entry.text.literal .entry.text))
        *(.literal .literal.* .text .text.*)
    } :text
    . = ALIGN(ADDR(.text) + SIZEOF(.text), 32) - 0x06000000;
    .rodata : ALIGN(32) {
        *(.rodata .rodata.* .srodata .srodata.*)
    } :rodata
    . = xip_data_base;
    .data : ALIGN(32) {
        *(.data .data.* .sdata .sdata.*)
    } :data
    .bss (NOLOAD) : ALIGN(4) {
        *(.bss .bss.* .sbss .sbss.*)
        *(COMMON)
    } :data
    ASSERT(ADDR(.bss) + SIZEOF(.bss) <= 0x3fcefc00, "XIP static RAM exceeds available DRAM")
    /DISCARD/ : { *(.comment .eh_frame .note.GNU-stack) }
}
