CROSS ?= xtensa-esp32s3-elf-
CC    := $(CROSS)gcc
AR    := $(CROSS)ar
LD    := $(CROSS)ld

CFLAGS := -std=gnu11 -Os -ffreestanding -nostdlib -Wall -Wextra -mlongcalls -mtext-section-literals -fno-builtin \
          -Iinclude -I../include -MMD -MP
PIE_CFLAGS := $(CFLAGS) -fPIC
PIE_LDFLAGS := -pie --no-dynamic-linker -z max-page-size=32 -T app.ld -nostdlib
BUILD := ../build/apps
APP_ARENA ?= 0
APP_SLOTS ?= 1
EXAMPLES := hello led_demo rng_demo sensors_pm_demo timers_pwm_demo comm_demo fs_demo dsp_demo region_probe smp_bench dyad_bench dyad_bench_hw crypto_test crypto_ext hw_probe uio_led checkpoint_probe big_pie
ELFS := $(addprefix $(BUILD)/,$(addsuffix .elf,$(EXAMPLES))) $(BUILD)/preempt-a.elf $(BUILD)/preempt-b.elf $(BUILD)/protected-hello.elf $(BUILD)/arena-large.elf $(BUILD)/protected-large.elf

.PHONY: all clean FORCE
all: $(BUILD) $(BUILD)/libdyad.a $(BUILD)/crt0.o $(BUILD)/libdyad_static.a $(BUILD)/crt0_static.o $(ELFS)

$(BUILD):
	mkdir -p $(BUILD)

# Default dynamic split-bus PIE runtime objects
$(BUILD)/crt0.o: crt0.S Makefile | $(BUILD)
	$(CC) $(PIE_CFLAGS) -c $< -o $@

$(BUILD)/libdyad.o: libdyad.c Makefile | $(BUILD)
	$(CC) $(PIE_CFLAGS) -c $< -o $@

$(BUILD)/libdyad.a: $(BUILD)/libdyad.o
	$(AR) rcs $@ $<

# Non-PIC runtime objects for flash XIP and World 1 executables
$(BUILD)/crt0_static.o: crt0.S Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/libdyad_static.o: libdyad.c Makefile | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/libdyad_static.a: $(BUILD)/libdyad_static.o
	$(AR) rcs $@ $<

# Re-link configurable World 1 targets when their arena profile changes.
$(BUILD)/app-link-profile: FORCE | $(BUILD)
	@printf '%s %s\n' '$(APP_ARENA)' '$(APP_SLOTS)' > $@.tmp
	@cmp -s $@.tmp $@ || mv $@.tmp $@
	@rm -f $@.tmp

$(BUILD)/xip-%.o: examples/%.c Makefile | $(BUILD)
	$(CC) $(CFLAGS) -fno-pic -ffunction-sections -fdata-sections -c $< -o $@

$(BUILD)/%.elf: examples/%.c $(BUILD)/crt0.o $(BUILD)/libdyad.a app.ld Makefile
	$(CC) $(PIE_CFLAGS) -MT $@ -MF $(@:.elf=.d) -c $< -o $(BUILD)/$*.o
	$(LD) $(PIE_LDFLAGS) -o $@ $(BUILD)/crt0.o $(BUILD)/$*.o $(BUILD)/libdyad.a

$(BUILD)/proc_exit_probe.elf: ../tests/proc_exit_probe.c $(BUILD)/crt0.o $(BUILD)/libdyad.a app.ld Makefile
	$(CC) $(PIE_CFLAGS) -MT $@ -MF $(@:.elf=.d) -c $< -o $(@:.elf=.o)
	$(LD) $(PIE_LDFLAGS) -o $@ $(BUILD)/crt0.o $(@:.elf=.o) $(BUILD)/libdyad.a

$(BUILD)/preempt-a.elf: PROBE_ID := a
$(BUILD)/preempt-b.elf: PROBE_ID := b
$(BUILD)/preempt-a.elf $(BUILD)/preempt-b.elf: examples/preempt_probe.c $(BUILD)/crt0.o $(BUILD)/libdyad.a app.ld Makefile
	$(CC) $(PIE_CFLAGS) -DPROBE_ID='"$(PROBE_ID)"' -MT $@ -MF $(@:.elf=.d) -c $< -o $(@:.elf=.o)
	$(LD) $(PIE_LDFLAGS) -o $@ $(BUILD)/crt0.o $(@:.elf=.o) $(BUILD)/libdyad.a

$(BUILD)/arena-large.elf: examples/arena_probe.c $(BUILD)/crt0.o $(BUILD)/libdyad.a app.ld Makefile
	$(CC) $(PIE_CFLAGS) -MT $@ -MF $(@:.elf=.d) -c $< -o $(@:.elf=.o)
	$(LD) $(PIE_LDFLAGS) -o $@ $(BUILD)/crt0.o $(@:.elf=.o) $(BUILD)/libdyad.a

$(BUILD)/protected-hello.elf: examples/hello.c $(BUILD)/crt0_static.o $(BUILD)/libdyad_static.a app_world1.ld Makefile $(BUILD)/app-link-profile
	$(CC) $(CFLAGS) -MT $@ -MF $(@:.elf=.d) -c $< -o $(@:.elf=.o)
	$(LD) --defsym=app_arena=$(APP_ARENA) --defsym=app_slots=$(APP_SLOTS) -T app_world1.ld -nostdlib -o $@ $(BUILD)/crt0_static.o $(@:.elf=.o) $(BUILD)/libdyad_static.a

$(BUILD)/protected-large.elf: examples/arena_probe.c $(BUILD)/crt0_static.o $(BUILD)/libdyad_static.a app_world1.ld Makefile $(BUILD)/app-link-profile
	$(CC) $(CFLAGS) -MT $@ -MF $(@:.elf=.d) -c $< -o $(@:.elf=.o)
	$(LD) --defsym=app_slots=4 -T app_world1.ld -nostdlib -o $@ $(BUILD)/crt0_static.o $(@:.elf=.o) $(BUILD)/libdyad_static.a

# Optional memory stress image; include via root make image EXTRA_APPS=build/apps/large-pie.elf.
$(BUILD)/large-pie.elf: examples/big_pie.c $(BUILD)/crt0.o $(BUILD)/libdyad.a app.ld Makefile
	$(CC) $(PIE_CFLAGS) -DBIG_PIE_STEPS=16384 -MT $@ -MF $(@:.elf=.d) -c $< -o $(@:.elf=.o)
	$(LD) $(PIE_LDFLAGS) -o $@ $(BUILD)/crt0.o $(@:.elf=.o) $(BUILD)/libdyad.a

-include $(wildcard $(BUILD)/xip-*.d) $(BUILD)/crt0.d $(BUILD)/libdyad.d $(BUILD)/crt0_static.d $(BUILD)/libdyad_static.d $(BUILD)/proc_exit_probe.d $(BUILD)/large-pie.d $(ELFS:.elf=.d)

clean:
	rm -rf $(BUILD)
