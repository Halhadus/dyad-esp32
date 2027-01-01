CROSS ?= xtensa-esp32s3-elf-
export CROSS

.PHONY: all kernel stage0 sdk clean distclean

all: kernel stage0 sdk

kernel: app-digests
	$(MAKE) -C kernel all XIP_APPS="$(XIP_APPS)" PYTHON="$(PYTHON)"

stage0:
	$(MAKE) -C stage0 all

sdk:
	$(MAKE) -C sdk all $(addprefix ../build/apps/xip-,$(addsuffix .o,$(XIP_APPS))) $(patsubst build/apps/%,../build/apps/%,$(filter build/apps/large-pie.elf,$(EXTRA_APPS)))

clean:
	$(MAKE) -C kernel clean
	$(MAKE) -C stage0 clean
	$(MAKE) -C sdk clean

distclean: clean
	rm -rf build

HOST_CC ?= cc
.PHONY: rootfs
ROOT_APPS := $(addprefix build/apps/,hello.elf led_demo.elf rng_demo.elf sensors_pm_demo.elf timers_pwm_demo.elf comm_demo.elf fs_demo.elf dsp_demo.elf region_probe.elf smp_bench.elf dyad_bench.elf dyad_bench_hw.elf crypto_test.elf crypto_ext.elf hw_probe.elf uio_led.elf checkpoint_probe.elf protected-hello.elf arena-large.elf protected-large.elf preempt-a.elf preempt-b.elf big_pie.elf)
XIP_APPS ?= hello xip_demo dyad_bench crypto_test region_probe
EXTRA_APPS ?=
.PHONY: app-digests
app-digests: sdk
	$(PYTHON) tools/app_digests.py build/app_digests.h $(ROOT_APPS) $(EXTRA_APPS)

rootfs: sdk build/mkrootfs
	build/mkrootfs build/rootfs.bin $(ROOT_APPS) $(EXTRA_APPS)

build/mkrootfs: tools/mkrootfs.c kernel/fs/littlefs/lfs.c kernel/fs/littlefs/lfs_util.c \
                kernel/fs/littlefs/lfs.h kernel/fs/littlefs/lfs_util.h
	mkdir -p build
	$(HOST_CC) -O2 -Wall -Wextra -Ikernel/fs/littlefs $(filter %.c,$^) -o $@

PYTHON ?= python3
ESPTOOL ?= $(PYTHON) -m esptool
QEMU ?= qemu-system-xtensa
QEMU_ARGS ?=
.PHONY: image qemu-test
image: kernel stage0 rootfs
	$(ESPTOOL) --chip esp32s3 elf2image --flash-size 4MB --flash-mode dio --flash-freq 80m -o build/stage0-image.bin build/stage0.elf
	$(ESPTOOL) --chip esp32s3 elf2image --flash-size 4MB --flash-mode dio --flash-freq 80m --secure-pad-v2 -o build/kernel-image.bin build/dyad-kernel.elf
	$(PYTHON) -c 'from pathlib import Path; assert Path("build/kernel-image.bin").stat().st_size + 4096 <= 0xc0000, "kernel image leaves no Secure Boot signature sector"'
	$(ESPTOOL) --chip esp32s3 merge-bin --pad-to-size 4MB -o build/flash.bin 0 build/stage0-image.bin 0x10000 build/kernel-image.bin 0xd0000 build/rootfs.bin

qemu-test: image
	cp build/flash.bin build/qemu-test-flash.bin
	$(PYTHON) tests/qemu_smoke.py build/qemu-test-flash.bin --qemu "$(QEMU)" $(QEMU_ARGS)
