/* SPDX-License-Identifier: GPL-3.0-or-later */
ENTRY(_start)
PROVIDE(app_arena = 0);
PROVIDE(app_world1 = 0);
PROVIDE(app_slots = 1);
ASSERT(app_world1 == 0 || app_world1 == 1, "invalid World 1 mode")
ASSERT(app_arena >= 0 && app_arena < 4, "invalid app arena")
ASSERT(app_slots >= 1 && app_slots <= 4 - app_arena, "invalid app arena span")
PHDRS
{
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}
MEMORY
{
    iram (RX) : ORIGIN = 0x40390000 + app_arena * 0x4000 + app_world1 * 0x400, LENGTH = app_slots * 0x4000 - app_world1 * 0x400
    dram (RW) : ORIGIN = app_world1 ? 0x3fcd8000 + app_arena * 0x2000 : 0x3fce0000 + app_arena * 0x1000, LENGTH = app_slots * 0x1000
}
SECTIONS
{
    .text : ALIGN(4) {
        KEEP(*(.entry.literal .entry.text.literal))
        KEEP(*(.entry.text))
        *(.literal .literal.* .text .text.*)
    } > iram :text
    .data : ALIGN(4) { *(.rodata .rodata.* .data .data.* .sdata .sdata.*) } > dram :data
    .bss (NOLOAD) : ALIGN(4) { *(.bss .bss.* .sbss .sbss.*) *(COMMON)
        /* Reserve the requested span with PT_LOAD p_memsz, not file padding. */
        . = app_slots > 1 ? MAX(., ORIGIN(dram) + LENGTH(dram)) : .;
    } > dram :data
    /DISCARD/ : { *(.eh_frame) }
}
