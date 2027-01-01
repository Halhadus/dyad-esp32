/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Default Dyad userspace linker script: split-bus relocatable PIE.
 *   - RX segment (.text, literals, .rela.dyn) linked at canonical I-bus origin 0x42000000.
 *   - RW segment (.dynamic, .got, .rodata, .data, .bss) linked at canonical D-bus origin 0x3c000000.
 * The kernel relocates both segments dynamically into PSRAM (I-bus/D-bus) or the internal
 * SRAM fallback pool via R_XTENSA_RELATIVE entries. No fixed arena or 16 KiB limit applies.
 */
ENTRY(_start)

PHDRS
{
    data PT_LOAD FLAGS(6);
    text PT_LOAD FLAGS(5);
    dynamic PT_DYNAMIC;
}

SECTIONS
{
    . = 0x42000000;
    .text : ALIGN(4) {
        KEEP(*(.entry.literal .entry.text.literal))
        KEEP(*(.entry.text))
        *(.literal .literal.* .text .text.*)
    } :text
    .rela.dyn : ALIGN(4) {
        *(.rela.dyn)
    } :text

    . = 0x3c000000;
    .dynamic : ALIGN(4) {
        *(.dynamic)
    } :data :dynamic
    .got : ALIGN(4) {
        *(.got .got.* .got.loc)
    } :data
    .rodata : ALIGN(4) {
        *(.rodata .rodata.*)
    } :data
    .data : ALIGN(4) {
        *(.data .data.* .sdata .sdata.*)
    } :data
    .bss (NOLOAD) : ALIGN(4) {
        *(.bss .bss.* .sbss .sbss.*)
        *(COMMON)
    } :data

    /DISCARD/ : {
        *(.interp)
        *(.hash)
        *(.dynsym)
        *(.dynstr)
        *(.eh_frame)
    }
}
