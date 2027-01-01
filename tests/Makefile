CC := gcc
CFLAGS := -O2 -fno-builtin -DHOST_TEST -Wall -Wextra -Wno-unused-parameter -I../include -I../kernel/include -std=gnu11

MODULE_TESTS := test_hw_obj test_core_subsystems test_hw_periph test_hw_media test_ext4 test_hw_coreext test_hw_abi9
.PHONY: all run clean
all: $(MODULE_TESTS) test_kernel_subsystems test_vfs test_elf test_elf_arenas test_elf_pie test_subsystems test_console_uio test_coproc_lazy test_coproc_eager test_platform_ext test_cap_ext test_comm_mmio test_timer_dma_mmio test_lcd_mmio test_spi_mmio test_fat32_read test_lfs_port test_usb_cdc_mmio test_sync

test_hw_obj: test_hw_obj.c ../kernel/core/hw_obj.c
test_core_subsystems: test_core_subsystems.c ../kernel/core/rt_sync.c ../kernel/core/hw_bus.c ../kernel/core/hw_sec.c ../kernel/core/hw_ctl.c
test_hw_periph: test_hw_periph.c ../kernel/core/hw_periph.c
test_hw_media: test_hw_media.c ../kernel/core/hw_media.c
test_ext4: test_ext4.c ../kernel/core/hw_pwr.c ../kernel/core/hw_crypto.c ../kernel/core/hw_ioext.c ../kernel/core/hw_busext.c
test_hw_coreext: test_hw_coreext.c ../kernel/core/hw_coreext.c
test_hw_abi9: test_hw_abi9.c ../kernel/core/hw_abi9.c

$(MODULE_TESTS):
	$(CC) $(CFLAGS) -o $@ $^

test_kernel_subsystems: test_kernel_subsystems.c ../kernel/core/log.c ../kernel/core/trace.c ../kernel/core/devmodel.c \
	../kernel/core/rgroup.c ../kernel/core/accel.c ../kernel/core/cap_sec_store.c ../kernel/mm/heap.c ../kernel/mm/slab.c \
	../kernel/mm/mm_adv.c ../kernel/lib/string.c ../kernel/lib/printf.c ../kernel/lib/simd_lib.c \
	../kernel/fs/block.c ../kernel/sched/ipc.c
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $^ -lm

test_platform_ext: test_platform_ext.c ../kernel/mm/buf_owner.c ../kernel/core/io_async.c ../kernel/core/parallel.c \
	../kernel/core/res_broker.c ../kernel/core/profiler.c ../kernel/core/supervisor.c ../kernel/core/crypto_svc.c ../kernel/core/sys_diag.c ../kernel/core/hwcap.c ../kernel/core/hw_session.c ../kernel/core/hw_pipe.c ../kernel/core/bus_proto.c ../kernel/core/cap_sec_store.c \
	../kernel/sched/sec_policy.c ../kernel/drivers/media_fw.c ../kernel/drivers/wifi_ble_abi.c ../kernel/fs/gpt_fat.c \
	../kernel/fs/block.c ../kernel/mm/heap.c ../kernel/mm/slab.c ../kernel/lib/string.c ../kernel/lib/printf.c ../kernel/lib/simd_lib.c
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $^ -lm

test_cap_ext: test_cap_ext.c ../kernel/core/cap_core.c ../kernel/core/cap_io_dma.c ../kernel/core/cap_buses.c \
	../kernel/core/cap_analog_pwm.c ../kernel/core/cap_media_net.c ../kernel/core/cap_pwr_rf.c \
	../kernel/core/cap_sec_store.c ../kernel/core/cap_sys_rt.c ../kernel/core/hwcap.c ../kernel/core/bus_proto.c \
	../kernel/mm/heap.c ../kernel/mm/slab.c ../kernel/lib/string.c ../kernel/lib/printf.c
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $^ -lm

test_vfs: test_vfs.c ../kernel/fs/vfs.c ../kernel/fs/devfs.c ../kernel/mm/heap.c ../kernel/mm/slab.c ../kernel/lib/string.c
	$(CC) $(CFLAGS) -o $@ $^

test_elf: test_elf.c ../kernel/sched/elf.c ../kernel/mm/heap.c ../kernel/mm/slab.c
	$(CC) $(CFLAGS) -ffunction-sections -Wl,--gc-sections -o $@ $< ../kernel/mm/heap.c ../kernel/mm/slab.c

test_elf_arenas: test_elf_arenas.c ../kernel/sched/elf.c
	$(CC) $(CFLAGS) -DDYAD_ELF_ARENA_TEST -ffunction-sections -Wl,--gc-sections,--defsym,_protected_data=0x3fcd8000 -no-pie -o $@ $<

test_elf_pie: test_elf_pie.c ../kernel/sched/elf.c ../kernel/mm/heap.c ../kernel/mm/slab.c
	$(CC) $(CFLAGS) -ffunction-sections -Wl,--gc-sections -o $@ $< ../kernel/mm/heap.c ../kernel/mm/slab.c

test_subsystems: test_subsystems.c ../kernel/core/bootenv.c
	$(CC) $(CFLAGS) -o $@ $^

test_console_uio: test_console_uio.c ../kernel/core/log.c ../kernel/lib/printf.c
	$(CC) $(CFLAGS) -o $@ $^

test_comm_mmio: test_comm_mmio.c ../kernel/core/bus_proto.c ../kernel/core/cap_media_net.c \
	../kernel/drivers/can.c ../kernel/drivers/uhci.c ../kernel/arch/xtensa/regs.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $(filter-out ../kernel/drivers/% %.h,$^)

test_fat32_read: test_fat32_read.c ../kernel/fs/gpt_fat.c
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $<

test_spi_mmio: test_spi_mmio.c ../kernel/drivers/spi.c ../kernel/arch/xtensa/regs.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $<

test_timer_dma_mmio: test_timer_dma_mmio.c ../kernel/drivers/gptimer.c ../kernel/drivers/gdma.c ../kernel/arch/xtensa/regs.h ../kernel/arch/xtensa/wcl.h ../kernel/core/cap_io_dma.c
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $< ../kernel/core/cap_io_dma.c

test_lcd_mmio: test_lcd_mmio.c ../kernel/drivers/lcd_cam.c ../kernel/arch/xtensa/regs.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $<

test_usb_cdc_mmio: test_usb_cdc_mmio.c ../kernel/drivers/usb_cdc.c ../kernel/arch/xtensa/regs.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $<

test_lfs_port: test_lfs_port.c ../kernel/fs/lfs_port.c ../kernel/fs/littlefs/lfs.c ../kernel/fs/littlefs/lfs_util.c
	$(CC) $(CFLAGS) -DLFS_THREADSAFE -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR -DLFS_NO_MALLOC -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $(filter-out ../kernel/fs/lfs_port.c,$^)

test_sync: test_sync.c ../kernel/sched/sync.c
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $^

test_coproc_lazy test_coproc_eager: test_coproc.c ../kernel/sched/sched.c ../kernel/include/dyad/irq.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -DCONFIG_LAZY_COPROC=$(if $(findstring lazy,$@),1,0) -o $@ $<

run: all
	@set -e; for t in $(MODULE_TESTS); do ./$$t; done
	./test_kernel_subsystems
	./test_platform_ext
	./test_cap_ext
	./test_vfs
	./test_elf
	./test_elf_arenas
	./test_elf_pie
	./test_subsystems
	./test_console_uio
	./test_comm_mmio
	./test_timer_dma_mmio
	./test_lcd_mmio
	./test_spi_mmio
	./test_fat32_read
	./test_lfs_port
	./test_usb_cdc_mmio
	./test_sync
	./test_coproc_lazy
	./test_coproc_eager
	python3 test_boot.py
	python3 test_tools.py

clean:
	rm -f $(MODULE_TESTS) test_kernel_subsystems test_platform_ext test_cap_ext test_vfs test_elf test_elf_arenas test_elf_pie test_subsystems test_console_uio test_coproc_lazy test_coproc_eager test_comm_mmio test_timer_dma_mmio test_lcd_mmio test_spi_mmio test_fat32_read test_lfs_port test_usb_cdc_mmio test_sync
