/* SPDX-License-Identifier: GPL-3.0-or-later */
ENTRY(stage0_entry)

MEMORY
{
    iram_seg (RWX) : org = 0x403c8700, len = 0x3000
    dram_seg (RW)  : org = 0x3fce4700, len = 0x5000
}

SECTIONS
{
    .text : ALIGN(4)
    {
        KEEP(*(.entry.literal))
        KEEP(*(.entry.text))
        *(.literal .literal.* .text .text.*)
    } > iram_seg

    .data : ALIGN(4)
    {
        *(.data .data.*)
        *(.rodata .rodata.*)
    } > dram_seg

    .bss (NOLOAD) : ALIGN(4)
    {
        _sbss = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(4);
        _ebss = .;
    } > dram_seg
}

/* ESP32-S3 SOC_ROM_STACK_START - SOC_ROM_STACK_SIZE. The loader uses
   the ROM stack up to the final jump. IRAM also has a DRAM alias. */
ASSERT(_ebss <= 0x3fce9710, "stage0 overlaps ROM boot stack")
ASSERT(ORIGIN(iram_seg) - 0x6f0000 >= 0x3fcd8000, "stage0 overlaps kernel DRAM")
ASSERT(ORIGIN(iram_seg) + LENGTH(iram_seg) - 0x6f0000 <= ORIGIN(dram_seg),
       "stage0 IRAM/DRAM alias overlap")
