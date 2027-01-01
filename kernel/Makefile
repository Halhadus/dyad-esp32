.DEFAULT_GOAL := all
CROSS ?= xtensa-esp32s3-elf-
CC    := $(CROSS)gcc
AS    := $(CROSS)as
LD    := $(CROSS)ld
AR    := $(CROSS)ar
NM := $(CROSS)nm
OBJCOPY := $(CROSS)objcopy
SIZE  := $(CROSS)size

CFLAGS := -Os -ffreestanding -nostdlib -Wall -Wextra -Wno-unused-parameter \
          -mlongcalls -mtext-section-literals -mno-target-align -fno-builtin -fno-stack-protector \
          -ffunction-sections -fdata-sections -MMD -MP \
          $(EXTRA_CFLAGS) -std=gnu11 -Iinclude -I../include -Iarch/xtensa -Ifs/littlefs -I../build \
          -DLFS_THREADSAFE -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR -DLFS_NO_MALLOC -DLFS_NO_ASSERT
ASFLAGS := -mlongcalls -Iinclude
LIBGCC := $(shell $(CC) -print-libgcc-file-name)
LDFLAGS := -T ld/kernel.ld -T ld/rom.ld -nostdlib --gc-sections

ASM_SRCS := arch/xtensa/entry.S arch/xtensa/vectors.S arch/xtensa/context.S arch/xtensa/dsp_pie.S
C_SRCS := \
	arch/xtensa/cpu.c arch/xtensa/irq.c arch/xtensa/cache.c arch/xtensa/pms.c arch/xtensa/dsp.c arch/xtensa/debug.c \
	lib/string.c lib/printf.c lib/crc.c lib/simd_lib.c \
	core/main.c core/log.c core/trace.c core/panic.c core/time.c core/power.c core/runtime_pm.c core/thermal.c core/bootenv.c core/update.c core/devmodel.c core/rgroup.c core/accel.c core/io_async.c core/parallel.c core/res_broker.c core/profiler.c core/supervisor.c core/crypto_svc.c core/sys_diag.c core/hwcap.c core/hw_session.c core/hw_obj.c core/rt_sync.c core/hw_bus.c core/hw_sec.c core/hw_ctl.c core/hw_coreext.c core/hw_abi9.c core/hw_periph.c core/hw_media.c core/hw_pwr.c core/hw_crypto.c core/hw_ioext.c core/hw_busext.c core/hw_pipe.c core/bus_proto.c core/cap_core.c core/cap_io_dma.c core/cap_buses.c core/cap_analog_pwm.c core/cap_media_net.c core/cap_pwr_rf.c core/cap_sec_store.c core/cap_sys_rt.c \
	mm/heap.c mm/slab.c mm/psram.c mm/region.c mm/mm_adv.c mm/buf_owner.c \
	sched/sched.c sched/sync.c sched/kobj.c sched/proc.c sched/elf.c sched/checkpoint.c sched/ipc.c sched/syscall.c sched/sec_policy.c \
	drivers/gpio.c drivers/gpio_adv.c drivers/uart.c drivers/uhci.c drivers/usb_cdc.c drivers/spi.c drivers/flash.c \
	drivers/efuse.c drivers/rng.c drivers/aes.c drivers/sha.c drivers/rsa.c \
	drivers/hmac.c drivers/ds.c drivers/led.c drivers/wdt.c drivers/gptimer.c drivers/uio.c \
	drivers/ulp.c drivers/radio.c drivers/wifi_ble_abi.c drivers/media_fw.c drivers/gdma.c drivers/brownout.c drivers/i2c_int.c drivers/button.c drivers/rtc.c \
	drivers/adc.c drivers/pwm.c drivers/pulse.c drivers/comm.c \
	drivers/rmt.c drivers/audio.c drivers/can.c drivers/sdmmc.c drivers/lcd_cam.c \
	fs/vfs.c fs/xipfs.c fs/block.c fs/gpt_fat.c fs/devfs.c fs/procfs.c fs/lfs_port.c \
	fs/littlefs/lfs.c fs/littlefs/lfs_util.c \
	host/host.c host/shell.c

USB_SRC := drivers/usb/tinyusb/src
CFLAGS += -I$(USB_SRC) -Idrivers/usb -DDYAD_TINYUSB
C_SRCS += drivers/usb/otg.c drivers/usb/usb_host.c $(addprefix $(USB_SRC)/,tusb.c common/tusb_fifo.c \
	device/usbd.c device/usbd_control.c class/hid/hid_device.c class/msc/msc_device.c \
	class/vendor/vendor_device.c portable/synopsys/dwc2/dwc2_common.c portable/synopsys/dwc2/dcd_dwc2.c)

OBJS := $(ASM_SRCS:.S=.o) $(C_SRCS:.c=.o)

BUILD := ../build
TARGET_ELF := $(BUILD)/dyad-kernel.elf
TARGET_BIN := $(BUILD)/dyad-kernel.bin

.PHONY: all clean FORCE
PYTHON ?= python3
XIP_APPS ?= hello xip_demo dyad_bench crypto_test region_probe
XIP_OBJS := $(addprefix $(BUILD)/apps/xip-,$(addsuffix .o,$(XIP_APPS)))
XIP_ARGS := $(foreach app,$(XIP_APPS),--app $(app).elf=$(BUILD)/apps/xip-$(app).o)

# Recompile when a build profile or toolchain changes, not only after distclean.
$(BUILD)/kernel-build-profile: FORCE | $(BUILD)
	@printf '%s\n' '$(CROSS) $(CFLAGS) $(ASFLAGS)' > $@.tmp
	@cmp -s $@.tmp $@ || mv $@.tmp $@
	@rm -f $@.tmp

$(OBJS): $(BUILD)/kernel-build-profile

all: $(TARGET_ELF) $(TARGET_BIN)

$(BUILD):
	mkdir -p $(BUILD)

%.o: %.S
	$(CC) $(ASFLAGS) -c $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

sched/elf.o: $(BUILD)/app_digests.h
arch/xtensa/dsp.o arch/xtensa/debug.o \
lib/string.o lib/printf.o mm/heap.o mm/slab.o mm/region.o \
sched/kobj.o sched/checkpoint.o \
core/runtime_pm.o \
drivers/button.o \
drivers/gpio.o drivers/gpio_adv.o \
drivers/led.o: CFLAGS += -mno-longcalls

$(BUILD)/kernel-xip-profile: FORCE | $(BUILD)
	@printf '%s\n' '$(XIP_APPS)' > $@.tmp
	@cmp -s $@.tmp $@ || mv $@.tmp $@
	@rm -f $@.tmp

$(BUILD)/kernel-prelink.elf: $(OBJS) ld/kernel.ld ld/rom.ld | $(BUILD)
	$(LD) $(LDFLAGS) -o $@ $(OBJS) $(LIBGCC)

$(BUILD)/xip-catalog.bin: $(BUILD)/kernel-prelink.elf $(XIP_OBJS) $(BUILD)/kernel-xip-profile $(BUILD)/apps/crt0_static.o $(BUILD)/apps/libdyad_static.a ../sdk/app_xip.ld ../tools/xip_catalog.py
	$(PYTHON) ../tools/xip_catalog.py --nm $(NM) --ld $(LD) --kernel $< --script ../sdk/app_xip.ld --crt $(BUILD)/apps/crt0_static.o --lib $(BUILD)/apps/libdyad_static.a --output $@ $(XIP_ARGS)

$(BUILD)/xip-catalog.o: $(BUILD)/xip-catalog.bin
	$(OBJCOPY) -I binary -O elf32-xtensa-le -B xtensa --rename-section .data=.xip.catalog,alloc,load,readonly,data,contents $< $@

$(TARGET_ELF): $(OBJS) ld/kernel.ld ld/rom.ld $(BUILD)/xip-catalog.o | $(BUILD)
	$(LD) $(LDFLAGS) -Map=$(@:.elf=.map) -o $@ $(OBJS) $(BUILD)/xip-catalog.o $(LIBGCC)
	@test "$$($(NM) $(BUILD)/kernel-prelink.elf | awk '/ _xip_catalog_start$$/ {print $$1}')" = "$$($(NM) $@ | awk '/ _xip_catalog_start$$/ {print $$1}')"
	$(SIZE) $@

$(TARGET_BIN): $(TARGET_ELF)
	$(OBJCOPY) -O binary $< $@

-include $(C_SRCS:.c=.d)

clean:
	rm -f $(OBJS) $(C_SRCS:.c=.d) $(TARGET_ELF) $(TARGET_BIN) $(BUILD)/dyad-kernel.map $(BUILD)/kernel-prelink.elf $(BUILD)/xip-catalog.bin $(BUILD)/xip-catalog.o $(BUILD)/kernel-build-profile $(BUILD)/kernel-xip-profile
