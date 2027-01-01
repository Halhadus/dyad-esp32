/* SPDX-License-Identifier: GPL-3.0-or-later */
ENTRY(_start)

MEMORY
{
    iram0_seg (RX)  : org = 0x40378000, len = 0x018000
    dram0_seg (RW)  : org = 0x3fcb0000, len = 0x030000
    /* Leave the first aligned word for the WCL data-bus handshake. */
    rtc_seg   (RWX) : org = 0x50000010, len = 0x001fb0
    irom_seg  (RX)  : org = 0x42a00020, len = 0x0bffe0
    drom_seg  (R)   : org = 0x3cb00020, len = 0x0bffe0
}

SECTIONS
{
    .flash.text : ALIGN(4)
    {
        *(.xip.literal .xip.literal.*)
        *(.xip.text .xip.text.*)
        *shell.o(.literal .literal.* .text .text.*)
        *update.o(.literal .literal.* .text .text.*)
        *host.o(.literal .literal.* .text .text.*)
        *procfs.o(.literal .literal.* .text .text.*)
        *xipfs.o(.literal .literal.* .text .text.*)
        *spi.o(.literal .literal.* .text .text.*)
        *otg.o(.literal .literal.* .text .text.*)
        *usb_host.o(.literal .literal.* .text .text.*)
        *uhci.o(.literal .literal.* .text .text.*)
        *trace.o(.literal .literal.* .text .text.*)
        *devmodel.o(.literal .literal.* .text .text.*)
        *rgroup.o(.literal .literal.* .text .text.*)
        *accel.o(.literal .literal.* .text .text.*)
        *mm_adv.o(.literal .literal.* .text .text.*)
        *simd_lib.o(.literal .literal.* .text .text.*)
        *ipc.o(.literal .literal.* .text .text.*)
        *block.o(.literal .literal.* .text .text.*)
        /* The flash driver returns with cache access restored. */
        *lfs_port.o(.literal .literal.* .text .text.*)
        *lfs.o(.literal .literal.* .text .text.*)
        *lfs_util.o(.literal .literal.* .text .text.*)
        *rmt.o(.literal .literal.* .text .text.*)
        *audio.o(.literal .literal.* .text .text.*)
        *lcd_cam.o(.literal .literal.* .text .text.*)
        *sdmmc.o(.literal .literal.* .text .text.*)
        *can.o(.literal .literal.* .text .text.*)
        *comm.o(.literal .literal.* .text .text.*)
        *pulse.o(.literal .literal.* .text .text.*)
        *pwm.o(.literal .literal.* .text .text.*)
        *ulp.o(.literal .literal.* .text .text.*)
        *aes.o(.literal .literal.* .text .text.*)
        *rsa.o(.literal .literal.* .text .text.*)
        *hmac.o(.literal .literal.* .text .text.*)
        *ds.o(.literal .literal.* .text .text.*)
        *brownout.o(.literal .literal.* .text .text.*)
        *buf_owner.o(.literal .literal.* .text .text.*)
        *io_async.o(.literal .literal.* .text .text.*)
        *parallel.o(.literal .literal.* .text .text.*)
        *res_broker.o(.literal .literal.* .text .text.*)
        *profiler.o(.literal .literal.* .text .text.*)
        *supervisor.o(.literal .literal.* .text .text.*)
        *crypto_svc.o(.literal .literal.* .text .text.*)
        *sys_diag.o(.literal .literal.* .text .text.*)
        *hwcap.o(.literal .literal.* .text .text.*)
        *hw_session.o(.literal .literal.* .text .text.*)
        *hw_obj.o(.literal .literal.* .text .text.*)
        *rt_sync.o(.literal .literal.* .text .text.*)
        *hw_bus.o(.literal .literal.* .text .text.*)
        *hw_sec.o(.literal .literal.* .text .text.*)
        *hw_ctl.o(.literal .literal.* .text .text.*)
        *hw_coreext.o(.literal .literal.* .text .text.*)
        *hw_abi9.o(.literal .literal.* .text .text.*)
        *hw_periph.o(.literal .literal.* .text .text.*)
        *hw_media.o(.literal .literal.* .text .text.*)
        *hw_pwr.o(.literal .literal.* .text .text.*)
        *hw_crypto.o(.literal .literal.* .text .text.*)
        *hw_ioext.o(.literal .literal.* .text .text.*)
        *hw_busext.o(.literal .literal.* .text .text.*)
        *hw_pipe.o(.literal .literal.* .text .text.*)
        *bus_proto.o(.literal .literal.* .text .text.*)
        *cap_core.o(.literal .literal.* .text .text.*)
        *cap_io_dma.o(.literal .literal.* .text .text.*)
        *cap_buses.o(.literal .literal.* .text .text.*)
        *cap_analog_pwm.o(.literal .literal.* .text .text.*)
        *cap_media_net.o(.literal .literal.* .text .text.*)
        *cap_pwr_rf.o(.literal .literal.* .text .text.*)
        *cap_sec_store.o(.literal .literal.* .text .text.*)
        *cap_sys_rt.o(.literal .literal.* .text .text.*)
        *sec_policy.o(.literal .literal.* .text .text.*)
        *media_fw.o(.literal .literal.* .text .text.*)
        *wifi_ble_abi.o(.literal .literal.* .text .text.*)
        *gpt_fat.o(.literal .literal.* .text .text.*)
        *efuse.o(.literal .literal.* .text .text.*)
        *adc.o(.literal .literal.* .text .text.*)
        *rtc.o(.literal .literal.* .text .text.*)
        *i2c_int.o(.literal .literal.* .text .text.*)
        *tusb.o(.literal .literal.* .text .text.*)
        *tusb_fifo.o(.literal .literal.* .text .text.*)
        *usbd.o(.literal .literal.* .text .text.*)
        *usbd_control.o(.literal .literal.* .text .text.*)
        *hid_device.o(.literal .literal.* .text .text.*)
        *msc_device.o(.literal .literal.* .text .text.*)
        *vendor_device.o(.literal .literal.* .text .text.*)
        *dwc2_common.o(.literal .literal.* .text .text.*)
        *dcd_dwc2.o(.literal .literal.* .text .text.*)
    } > irom_seg

    .flash.rodata : ALIGN(4)
    {
        *(.xip.rodata .xip.rodata.*)
        *shell.o(.rodata .rodata.*)
        *update.o(.rodata .rodata.*)
        *host.o(.rodata .rodata.*)
        *procfs.o(.rodata .rodata.*)
        *devmodel.o(.rodata .rodata.*)
        *rgroup.o(.rodata .rodata.*)
        *accel.o(.rodata .rodata.*)
        *trace.o(.rodata .rodata.*)
        *block.o(.rodata .rodata.*)
        *vfs.o(.rodata .rodata.*)
        *devfs.o(.rodata .rodata.*)
        *lfs_port.o(.rodata .rodata.*)
        *lfs.o(.rodata .rodata.*)
        *lfs_util.o(.rodata .rodata.*)
        *ipc.o(.rodata .rodata.*)
        *mm_adv.o(.rodata .rodata.*)
        *simd_lib.o(.rodata .rodata.*)
        *aes.o(.rodata .rodata.*)
        *rsa.o(.rodata .rodata.*)
        *hmac.o(.rodata .rodata.*)
        *ds.o(.rodata .rodata.*)
        *brownout.o(.rodata .rodata.*)
        *buf_owner.o(.rodata .rodata.*)
        *io_async.o(.rodata .rodata.*)
        *parallel.o(.rodata .rodata.*)
        *res_broker.o(.rodata .rodata.*)
        *profiler.o(.rodata .rodata.*)
        *supervisor.o(.rodata .rodata.*)
        *crypto_svc.o(.rodata .rodata.*)
        *sys_diag.o(.rodata .rodata.*)
        *hwcap.o(.rodata .rodata.*)
        *hw_session.o(.rodata .rodata.*)
        *hw_obj.o(.rodata .rodata.*)
        *rt_sync.o(.rodata .rodata.*)
        *hw_bus.o(.rodata .rodata.*)
        *hw_sec.o(.rodata .rodata.*)
        *hw_ctl.o(.rodata .rodata.*)
        *hw_coreext.o(.rodata .rodata.*)
        *hw_abi9.o(.rodata .rodata.*)
        *hw_periph.o(.rodata .rodata.*)
        *hw_media.o(.rodata .rodata.*)
        *hw_pwr.o(.rodata .rodata.*)
        *hw_crypto.o(.rodata .rodata.*)
        *hw_ioext.o(.rodata .rodata.*)
        *hw_busext.o(.rodata .rodata.*)
        *hw_pipe.o(.rodata .rodata.*)
        *bus_proto.o(.rodata .rodata.*)
        *cap_core.o(.rodata .rodata.*)
        *cap_io_dma.o(.rodata .rodata.*)
        *cap_buses.o(.rodata .rodata.*)
        *cap_analog_pwm.o(.rodata .rodata.*)
        *cap_media_net.o(.rodata .rodata.*)
        *cap_pwr_rf.o(.rodata .rodata.*)
        *cap_sec_store.o(.rodata .rodata.*)
        *cap_sys_rt.o(.rodata .rodata.*)
        *sec_policy.o(.rodata .rodata.*)
        *media_fw.o(.rodata .rodata.*)
        *wifi_ble_abi.o(.rodata .rodata.*)
        *gpt_fat.o(.rodata .rodata.*)
        *adc.o(.rodata .rodata.*)
        *spi.o(.rodata .rodata.*)
        *otg.o(.rodata .rodata.*)
        *usb_host.o(.rodata .rodata.*)
        *uhci.o(.rodata .rodata.*)
        *rmt.o(.rodata .rodata.*)
        *audio.o(.rodata .rodata.*)
        *lcd_cam.o(.rodata .rodata.*)
        *sdmmc.o(.rodata .rodata.*)
        *can.o(.rodata .rodata.*)
        *comm.o(.rodata .rodata.*)
        *pulse.o(.rodata .rodata.*)
        *pwm.o(.rodata .rodata.*)
        *ulp.o(.rodata .rodata.*)
        *efuse.o(.rodata .rodata.*)
        *rtc.o(.rodata .rodata.*)
        *i2c_int.o(.rodata .rodata.*)
        *tusb.o(.rodata .rodata.*)
        *tusb_fifo.o(.rodata .rodata.*)
        *usbd.o(.rodata .rodata.*)
        *usbd_control.o(.rodata .rodata.*)
        *hid_device.o(.rodata .rodata.*)
        *msc_device.o(.rodata .rodata.*)
        *vendor_device.o(.rodata .rodata.*)
        *dwc2_common.o(.rodata .rodata.*)
        *dcd_dwc2.o(.rodata .rodata.*)
        *runtime_pm.o(.rodata .rodata.*)
        *gpio_adv.o(.rodata .rodata.*)
        *elf.o(.rodata .rodata.*)
        *uio.o(.rodata .rodata.*)
        *xipfs.o(.rodata .rodata.*)
        . = ALIGN(32);
        _xip_catalog_start = .;
        KEEP(*(.xip.catalog))
        _xip_catalog_end = .;
    } > drom_seg

    .iram0.vectors : ALIGN(1024)
    {
        _vector_base = .;
        KEEP(*(.vectors .vectors.*))
    } > iram0_seg

    ASSERT((_vector_base & 0x3ff) == 0, "Misaligned VECBASE")
    ASSERT(SIZEOF(.iram0.vectors) >= 0x3c3 && SIZEOF(.iram0.vectors) <= 0x400,
           "Invalid S3 vector table size")

    .iram0.text : ALIGN(4)
    {
        _iram_start = .;
        KEEP(*(.entry.literal))
        KEEP(*(.entry.text))
        *(.iram1.literal .iram1.literal.* .iram1.text.literal .iram1.text.literal.*)
        *(.iram1 .iram1.*)
        *(.literal .literal.* .text .text.*)
        KEEP(*(.protected.gateway))
        _iram_end = .;
    } > iram0_seg

    .dram0.data : ALIGN(4)
    {
        _data_start = .;
        *(.dram1 .dram1.*)
        *(.data .data.*)
        *(.rodata .rodata.*)
        . = ALIGN(4);
        _initcall_start = .;
        KEEP(*(.initcall.0))
        KEEP(*(.initcall.1))
        KEEP(*(.initcall.2))
        KEEP(*(.initcall.3))
        KEEP(*(.initcall.4))
        KEEP(*(.initcall.5))
        KEEP(*(.initcall.6))
        KEEP(*(.initcall.7))
        _initcall_end = .;
        _data_end = .;
    } > dram0_seg

    .dram0.bss (NOLOAD) : ALIGN(16)
    {
        _bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        _bss_end = .;
    } > dram0_seg

    .dram0.noinit (NOLOAD) : ALIGN(16)
    {
        *(.noinit .noinit.*)
    } > dram0_seg

    .boot.stack (NOLOAD) : ALIGN(16)
    {
        . += 8192;
        _boot_stack_top = .;
        . += 1024;
        _exc_stack0_top = .;
        . += 1024;
        _exc_stack1_top = .;
    } > dram0_seg

    ASSERT((_boot_stack_top & 15) == 0 && (_exc_stack0_top & 15) == 0 &&
           (_exc_stack1_top & 15) == 0, "Xtensa stack alignment")
    _heap_internal_start = ALIGN(_exc_stack1_top, 16);
    _protected_data = 0x3fcd8000;
    _user_stack_base = _protected_data;
    _user_stack_limit = 0x3fce0000;
    _heap_internal_end = _protected_data;
    /* Region 0 minimum: 16 KiB. Region 1 (63 KiB minus XIP static data) is added in kernel_main();
       unused protected SRAM is reclaimed only when its ownership permits. */
    ASSERT(_heap_internal_start + 16384 <= _heap_internal_end, "Insufficient internal heap")
    ASSERT(_protected_gate >= 0x4039c3c4 - 0x20000, "World 1 gate out of branch range (low)")
    ASSERT(_protected_gate <= 0x403903c4 + 0x1ffff, "World 1 gate out of branch range (high)")

    .rtc.data : ALIGN(4)
    {
        *(.rtc.data .rtc.data.*)
    } > rtc_seg

    .rtc_noinit (NOLOAD) : ALIGN(4)
    {
        *(.rtc_noinit .rtc_noinit.*)
        . = ALIGN(4);
        _rtc_noinit_end = .;
    } > rtc_seg

    /DISCARD/ :
    {
        *(.comment)
        *(.eh_frame)
    }
}
