/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Fixed SRAM arena linker script for World 1 (PMS/WCL) isolated processes.
 * World 1 split registers require aligned internal SRAM instruction and data ranges.
 */
ENTRY(_start)
PROVIDE(app_arena = 0);
ASSERT(!DEFINED(app_world1), "app_world1 is no longer a linker option")
PROVIDE(app_slots = 1);
ASSERT(app_arena >= 0 && app_arena < 4, "invalid World 1 app arena")
ASSERT(app_slots >= 1 && app_slots <= 4 - app_arena, "invalid World 1 app arena span")

PHDRS
{
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}

MEMORY
{
    iram (RX) : ORIGIN = 0x40390000 + app_arena * 0x4000 + 0x400, LENGTH = app_slots * 0x4000 - 0x400
    dram (RW) : ORIGIN = 0x3fcd8000 + app_arena * 0x2000, LENGTH = app_slots * 0x1000
}

SECTIONS
{
    .text : ALIGN(4) {
        KEEP(*(.entry.literal .entry.text.literal))
        KEEP(*(.entry.text))
        *(.literal .literal.* .text .text.*)
    } > iram :text
    .data : ALIGN(4) {
        *(.rodata .rodata.* .data .data.* .sdata .sdata.*)
    } > dram :data
    .bss (NOLOAD) : ALIGN(4) {
        *(.bss .bss.* .sbss .sbss.*)
        *(COMMON)
        . = app_slots > 1 ? MAX(., ORIGIN(dram) + LENGTH(dram)) : .;
    } > dram :data
    /DISCARD/ : { *(.eh_frame) }
}
