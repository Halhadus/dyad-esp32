CROSS ?= xtensa-esp32s3-elf-
CC    := $(CROSS)gcc
LD    := $(CROSS)ld
OBJCOPY := $(CROSS)objcopy
SIZE  := $(CROSS)size

CFLAGS := -std=gnu11 -Os -ffreestanding -nostdlib -Wall -Wextra -mlongcalls -mtext-section-literals -fno-builtin -fno-stack-protector
LDFLAGS := -T boot.ld -T ../kernel/ld/rom.ld -nostdlib --gc-sections
LIBGCC := $(shell $(CC) $(CFLAGS) -print-libgcc-file-name)

BUILD := ../build

.PHONY: all clean
all: $(BUILD)/stage0.elf $(BUILD)/stage0.bin

$(BUILD):
	mkdir -p $(BUILD)

main.o: main.c
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/stage0.elf: main.o boot.ld ../kernel/ld/rom.ld | $(BUILD)
	$(LD) $(LDFLAGS) -Map=$(@:.elf=.map) -o $@ main.o $(LIBGCC)
	$(SIZE) $@

$(BUILD)/stage0.bin: $(BUILD)/stage0.elf
	$(OBJCOPY) -O binary $< $@

clean:
	rm -f main.o $(BUILD)/stage0.elf $(BUILD)/stage0.bin $(BUILD)/stage0.map
