CROSS ?= xtensa-esp32s3-elf-
CC    := $(CROSS)gcc
AR    := $(CROSS)ar
LD    := $(CROSS)ld

CFLAGS := -std=gnu11 -Os -ffreestanding -nostdlib -Wall -Wextra -mlongcalls -mtext-section-literals -fno-builtin \
          -Iinclude -I../include -MMD -MP
BUILD := ../build/apps
APP_ARENA ?= 0
APP_WORLD1 ?= 0
EXAMPLES := hello led_demo rng_demo sensors_pm_demo timers_pwm_demo comm_demo fs_demo dsp_demo region_probe smp_bench dyad_bench dyad_bench_hw crypto_test crypto_ext hw_probe uio_led checkpoint_probe
ELFS := $(addprefix $(BUILD)/,$(addsuffix .elf,$(EXAMPLES))) $(BUILD)/preempt-a.elf $(BUILD)/preempt-b.elf $(BUILD)/protected-hello.elf

.PHONY: all clean
all: $(BUILD) $(BUILD)/libdyad.a $(BUILD)/crt0.o $(ELFS)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/crt0.o: crt0.S Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/libdyad.o: libdyad.c Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/libdyad.a: $(BUILD)/libdyad.o
	$(AR) rcs $@ $<

$(BUILD)/%.elf: examples/%.c $(BUILD)/crt0.o $(BUILD)/libdyad.a app.ld Makefile
	$(CC) $(CFLAGS) -MT $@ -MF $(@:.elf=.d) -c $< -o $(BUILD)/$*.o
	$(LD) --defsym=app_arena=$(APP_ARENA) --defsym=app_world1=$(APP_WORLD1) -T app.ld -nostdlib -o $@ $(BUILD)/crt0.o $(BUILD)/$*.o $(BUILD)/libdyad.a

$(BUILD)/proc_exit_probe.elf: ../tests/proc_exit_probe.c $(BUILD)/crt0.o $(BUILD)/libdyad.a app.ld Makefile
	$(CC) $(CFLAGS) -MT $@ -MF $(@:.elf=.d) -c $< -o $(@:.elf=.o)
	$(LD) --defsym=app_arena=$(APP_ARENA) -T app.ld -nostdlib -o $@ $(BUILD)/crt0.o $(@:.elf=.o) $(BUILD)/libdyad.a

$(BUILD)/preempt-a.elf: ARENA := 1
$(BUILD)/preempt-a.elf: PROBE_ID := a
$(BUILD)/preempt-b.elf: ARENA := 2
$(BUILD)/preempt-b.elf: PROBE_ID := b
$(BUILD)/preempt-a.elf $(BUILD)/preempt-b.elf: examples/preempt_probe.c $(BUILD)/crt0.o $(BUILD)/libdyad.a app.ld Makefile
	$(CC) $(CFLAGS) -DPROBE_ID='"$(PROBE_ID)"' -MT $@ -MF $(@:.elf=.d) -c $< -o $(@:.elf=.o)
	$(LD) --defsym=app_arena=$(ARENA) -T app.ld -nostdlib -o $@ $(BUILD)/crt0.o $(@:.elf=.o) $(BUILD)/libdyad.a

$(BUILD)/protected-hello.elf: examples/hello.c $(BUILD)/crt0.o $(BUILD)/libdyad.a app.ld Makefile
	$(CC) $(CFLAGS) -MT $@ -MF $(@:.elf=.d) -c $< -o $(@:.elf=.o)
	$(LD) --defsym=app_world1=1 -T app.ld -nostdlib -o $@ $(BUILD)/crt0.o $(@:.elf=.o) $(BUILD)/libdyad.a

-include $(BUILD)/crt0.d $(BUILD)/libdyad.d $(BUILD)/proc_exit_probe.d $(ELFS:.elf=.d)

clean:
	rm -rf $(BUILD)
