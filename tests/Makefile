CC := gcc
CFLAGS := -O2 -fno-builtin -DHOST_TEST -Wall -Wextra -Wno-unused-parameter -I../include -I../kernel/include -std=gnu11

.PHONY: all run clean
all: test_kernel_subsystems test_vfs test_elf test_subsystems test_console_uio test_coproc_lazy test_coproc_eager test_platform_ext test_cap_ext test_comm_mmio test_timer_dma_mmio test_spi_mmio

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
	$(CC) $(CFLAGS) -ffunction-sections -Wl,--gc-sections -o $@ $^

test_subsystems: test_subsystems.c ../kernel/core/bootenv.c
	$(CC) $(CFLAGS) -o $@ $^

test_console_uio: test_console_uio.c ../kernel/core/log.c ../kernel/lib/printf.c
	$(CC) $(CFLAGS) -o $@ $^

test_comm_mmio: test_comm_mmio.c ../kernel/core/bus_proto.c ../kernel/core/cap_media_net.c \
	../kernel/drivers/can.c ../kernel/drivers/uhci.c ../kernel/arch/xtensa/regs.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $(filter-out ../kernel/drivers/% %.h,$^)

test_spi_mmio: test_spi_mmio.c ../kernel/drivers/spi.c ../kernel/arch/xtensa/regs.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $<

test_timer_dma_mmio: test_timer_dma_mmio.c ../kernel/drivers/gptimer.c ../kernel/drivers/gdma.c ../kernel/arch/xtensa/regs.h ../kernel/arch/xtensa/wcl.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $<

test_coproc_lazy test_coproc_eager: test_coproc.c ../kernel/sched/sched.c ../kernel/include/dyad/irq.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -DCONFIG_LAZY_COPROC=$(if $(findstring lazy,$@),1,0) -o $@ $<

run: all
	./test_kernel_subsystems
	./test_platform_ext
	./test_cap_ext
	./test_vfs
	./test_elf
	./test_subsystems
	./test_console_uio
	./test_comm_mmio
	./test_timer_dma_mmio
	./test_spi_mmio
	./test_coproc_lazy
	./test_coproc_eager
	python3 test_boot.py
	python3 test_tools.py

clean:
	rm -f test_kernel_subsystems test_platform_ext test_cap_ext test_vfs test_elf test_subsystems test_console_uio test_coproc_lazy test_coproc_eager test_comm_mmio test_timer_dma_mmio test_spi_mmio
