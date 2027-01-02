# Set CROSS if the compiler has another name or is not on the path
CROSS  ?= $(firstword $(patsubst %gcc,%,$(wildcard $(foreach p,riscv-none-elf riscv32-elf riscv64-elf riscv32-unknown-elf riscv64-unknown-elf,$(addsuffix /$(p)-gcc,$(subst :, ,$(PATH)) $(wildcard $(HOME)/.local/xpack/*/bin))))))
CC     := $(CROSS)gcc
CHIP   ?= rp2350 # or esp32c6
RAM_rp2350 := 0x20000000
RAM_esp32c6 := 0x40800000
OUT_rp2350 := build/riscv.elf
OUT_esp32c6 := build/esp32c6.elf
DEF_esp32c6 := -DESP32C6
OUT    := $(OUT_$(strip $(CHIP)))
CFLAGS := $(DEF_$(strip $(CHIP))) -march=rv32imac_zicsr_zifencei -mabi=ilp32 -O1 -g3 -std=gnu11 -Wall -Wextra -Werror -ffreestanding -msmall-data-limit=0
LDFLAGS := -T ram.ld -Wl,--defsym=ORIGIN_OF_RAM=$(RAM_$(strip $(CHIP))) -nostartfiles -nostdlib -Wl,--no-warn-rwx-segments

$(OUT): main.c ram.ld Makefile
	mkdir -p build
	$(CC) $(CFLAGS) main.c $(LDFLAGS) -lgcc -o $@
	$(CROSS)size $@
clean:
	rm -rf build
.PHONY: clean
