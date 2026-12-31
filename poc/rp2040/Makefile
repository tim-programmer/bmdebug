# CHIP=rp2350 for that one
CHIP   ?= rp2040
CPU    := $(if $(filter rp2350,$(CHIP)),-mcpu=cortex-m33 -DRP2350,-mcpu=cortex-m0plus)
CC     := arm-none-eabi-gcc
CFLAGS := $(CPU) -mthumb -O1 -g3 -std=gnu11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections
LDFLAGS := -T ram.ld -nostartfiles -Wl,--gc-sections,--no-warn-rwx-segments --specs=nano.specs --specs=nosys.specs

build/$(CHIP).elf: main.c ram.ld Makefile
	mkdir -p build
	$(CC) $(CFLAGS) main.c $(LDFLAGS) -o $@
	arm-none-eabi-size $@
clean:
	rm -rf build
.PHONY: clean
